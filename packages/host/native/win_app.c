// Windows host: a per-monitor DPI-aware Win32 window drawn with Direct3D 11,
// frames from a message loop that blocks while there is nothing to draw,
// input from window messages, and the input method through IMM32 (TSF input
// methods reach it through their IMM32 compatibility layer). A windowed program
// (the GUI subsystem: no console of its own), its life as an app's (win_life.h).
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00  // per-monitor DPI v2 (Windows 10 1703)
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <objbase.h>
#include <imm.h>
#include <psapi.h>
#include <powrprof.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "wake_slots.h"  // each window's wake its own (@hostapi.wake_after)
#include "invar_env.h"
#include "win_render.h"
#include "win_panel_backdrop.h"
#include <dwmapi.h>
#include "post.h"
#include "frame_late.h"
#include "frame_pace.h"
#include "embed_receipt.h"
#include "embed_prepare.h"
#include "embed_flags.h"
#include "win_reveal.h"
#include "win_suspend.h"
#include "away_frames.h"
#include "win_fg_take.h"
#include "win_key_trace.h"
#include "win_backdrop.h"
#include "win_stepdown.h"
#include "hit_rects.h"
#include "notice_front.h"
#include "win_display_change.h"
#include "win_embed_sched.h"
#include "win_ime.h"
#include "win_pointer_route.h"
#include "display_capture_math.h"
#include "win_display_capture_stream.h"
#include "win_closing.h"
#include "late_event.h"
#include "non_mod_keys.h"
#include "win_key_physical.h"  // the keys as the keyboard has them, for a key catcher that asks
#include "win_embed_key.h"
#include "win_system_tip.h"
#include "win_quit.h"
#include "role_size.h"
#include "relaunch_argv.h"  // the app run again (win_life.h relaunch)
#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011u
#endif
#ifndef WM_DPICHANGED_BEFOREPARENT
#define WM_DPICHANGED_BEFOREPARENT 0x02E2
#endif
#ifndef WM_DPICHANGED_AFTERPARENT
#define WM_DPICHANGED_AFTERPARENT 0x02E3
#endif
#ifndef WM_POINTERACTIVATE
#define WM_POINTERACTIVATE 0x024B
#endif
#ifndef PA_NOACTIVATE
#define PA_NOACTIVATE MA_NOACTIVATE
#endif
#ifndef WS_EX_NOREDIRECTIONBITMAP
#define WS_EX_NOREDIRECTIONBITMAP MB_WIN_EX_NOREDIRECTIONBITMAP
#endif
#include "term.h"
#include "tray_hide.h"
#include "win_flight.h"
#include "pointer_kinds.h"  // what pointing devices the machine has, judged as Chromium does
static void win_pointer_kinds_reread(void);
#include "first_window.h"
#include "locale_parse.h"
#include "app_calls.h"  // the app's own calls
#include "url_parts.h"  // what the log says of an address (mb_url_said)
#include "done_watch.h"
#include "keep_stage.h"  // a keep's part file, made exclusively
#include "win_overlay.h"
#include "win_capture_owner.h"

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "imm32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "powrprof.lib")
// Standalone GUI EXEs link with `-Wl,/SUBSYSTEM:WINDOWS` (no `/ENTRY:` flag) so
// `WinMainCRTStartup` enters `WinMain` below and forwards to Pion's `main`.
// Embedded `--no-main --emit-cdylib` DLLs automatically get `_DllMainCRTStartup`,
// resolve `main` weakly via `/ALTERNATENAME` without pulling `exe_main.obj`, and
// get a safe default `DllMain` via `/ALTERNATENAME` (preventing lld-link from
// accidentally binding `_DllMainCRTStartup`'s `DllMain` call to an imported
// system DLL's `DllMain` such as `XINPUT1_4!DllMain`, while still allowing a
// downstream C bridge to supply its own strong `DllMain`).
extern int main(int argc, char **argv);
int mb_win_no_main_stub(int argc, char **argv) {
  (void)argc;
  (void)argv;
  return 0;
}
#pragma comment(linker, "/ALTERNATENAME:main=mb_win_no_main_stub")
BOOL WINAPI mb_win_default_dll_main(HINSTANCE hinst, DWORD reason, LPVOID reserved) {
  (void)reserved;
  if (reason == DLL_PROCESS_ATTACH) {
    DisableThreadLibraryCalls(hinst);
  }
  return TRUE;
}
#pragma comment(linker, "/ALTERNATENAME:DllMain=mb_win_default_dll_main")
int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show) {
  (void)inst;
  (void)prev;
  (void)cmd;
  (void)show;
  return main(__argc, __argv);
}

mb_callbacks mb_cb;

// Back (host_native.pion `set_back`): a mouse's back button and Alt+Left, while the app takes it.
static mb_back_fn back_cb;
static int go_back(void);

// The run's first window: its life (win_life.h: put away, brought back, its icon, its state told), its notifications,
// what is posted to the run's thread
static HWND hwnd;
// each window's wake (@hostapi.wake_after, mb_now_ms()'s clock), and the run's own where no window is in place
static MBWakeSlots wakes;  // (none asked as made: zero, wake_slots.h)
_Static_assert(MB_WINS <= MB_WAKE_SLOTS, "each window its own wake: MB_WAKE_SLOTS at least MB_WINS");
static double building_for = -1.0;  // mb_now_ms() of the visible frame currently building, or -1
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
static HANDLE wake_timer;

// ---- the windows of one run (@hostapi.windows_in_process: mb_host_windows) ----
// Each window the app opens beside its first is a window of this run: its own HWND, its swap chain, composition target
// and canvas (win_render.cpp RenderWin), its native views (win_views.cpp: each view the window's it is placed in),
// drawn by the same program, the same device, pipelines, atlas, pictures and stream decoders, one button in the
// taskbar for each. The window drawn or handing input now is put in place for it (win_use: `ws`, and the renderer's)
// and the first put back after: what the app asks of the window then (its size, its scale, a frame, its input method,
// a drag, its cursor) is that window's, and the app is told which it is (mb_host_windows' 4). Closed by the person,
// the app is told (an outside event, MB_OUTSIDE_WINDOW) and the run goes on; the first put away (hidden, not destroyed),
// the windows beside it stay.
typedef struct WinSlot {
  HWND h;  // NULL: no window of that number
  int want_frame;
  // its scale (pixels per point), its content's zoom (@hostapi.set_window_zoom), the last frame's size in points
  double scale, window_content_zoom, frame_w, frame_h;
  // the input method: a field taking it, its caret (x, y, w, h in points, from set_ime), what is composed, a key's
  // first half
  int ime_active;
  // what the app's input method is to be told of this window waits for the window's next frame (window ops 12, 13:
  // @hostapi.ime_owed): ime_active may be out of date till then (frame_before_key)
  int ime_owed;
  int key_catching;
  WinPhys phys;  // …the keys as the keyboard has them, where that catcher asks for them (win_key_physical.h)
  // Physical VK -> exact framework key code dispatched to mb_cb.key on key-down (paired for MB_OUTSIDE_KEY_UP).
  struct {
    uint16_t vk;
    int32_t code;
  } held_keys[32];
  int held_key_count;
  MBNonModKeys phys_non_mod_keys;
  uint16_t cur_down_vk;
  int cur_down_active;
  int cur_down_repeat;
  int syskey_consumed;
  double caret[4];
  // how tall the system caret this window made is now, in pixels (0: it has none): ime_place makes it again as tall
  // as the caret's line where that changed
  int caret_px;
  int marked_len;
  int32_t ime_field_session;
  int ime_focus_recovery_pending;
  WCHAR high_surrogate;
  // the kind of field it is (mb_host_ime_action: @hostapi.ime_action_*), and whether the system's input method is
  // given the window now (ime_sync): never while a field of digits or a secret has the keys
  int32_t ime_action;
  int ime_associated;
  // the pointer's shape (@hostapi.set_cursor), whether its leaving is asked to be told (TrackMouseEvent), whether the
  // right button is down, and bitmask of mouse buttons currently holding SetCapture (bit 0: left, bit 1: middle)
  int cursor_kind, tracking_leave, right_down, mouse_captured_mask;
  // whether the canvas currently owns pointer hover, and whether an async hover reconciliation is queued
  int canvas_hovered, hover_sync_pending;
  // an inset window's maximize button where the app says (window_snap, in logical points) hit as the title bar's
  // own, so Windows 11's Snap Layouts open from it (converted to client pixels on demand at the live DPI); how the
  // pointer stands on it (0 off, 1 on, 2 pressing it, its press held: snap_held), the non-client area's leaving asked
  // to be told
  double snap_pt[4];
  int snap_state, snap_held, tracking_nc_leave;
  // the fingers down that it takes (0: a free place), the first of them down while it is (what may move the window),
  // its place on the screen (pixels); a finger moving the window from the app's top row (mb_host_window_drag in its
  // press): where it and the window were then, the window following it till it lifts (Windows' own move goes by the
  // mouse)
  UINT32 touch_taken[10], touch_first;
  POINT touch_screen, touch_move_from;
  RECT touch_move_rect;
  int touch_moving;
  // a window beside the first, out of sight (cloaked) till its first frame is presented (win_open, held_shown); or
  // any top-level window (the first too) brought back from hidden with its swap chain trimmed, till its first frame
  // back is (win_reshow_hold)
  int held;
  // deferred front request received while this window is cloaked (`held != 0`); consumed on uncloak (held_shown_now)
  int front_on_uncloak;
  // its swap chain taken to 16x16 by a trim (win_note_trimmed), till a frame of it is presented again; the buffer's
  // generation (buf_gen) and the one the frame under way began on (frame_buf_gen, draw_frame): a frame whose buffer a
  // trim took meanwhile is not presented (win_reveal.h mb_win_buffer_lost, mb_win_frame_lost)
  int trimmed;
  uint64_t buf_gen, frame_buf_gen;
  // the size in pixels its last frame drawn was set at (draw_frame): a WM_SIZE to another drawn at once (win_size_sync)
  int drawn_pw, drawn_ph;
  // transparent borderless child window (win_open clear), floating panel mode, overlay level, resign step-down, click-through, and app-managed visibility/cloak override
  int clear, panel, borderless, desired_level, step_down_on_resign, no_activate, no_activate_on_press, ignores_mouse,
      layered_by_ignores, exclude_capture, syncing_exclude_capture, hidden_by_app, keep_cloaked;
  // cloaked by DWM as Invar last set it (cloak): held or not, kept cloaked by the app (keep_cloaked) after its frame,
  // closing; WindowFromPoint finds it all the same, so it passes the pointer through (win_slot_click_through)
  int cloaked;
  // declarative per-region mouse hit-test state (hit_rects.h)
  MbHitRects hit_rects;
  int hit_cursor_inside;
  // Requested and effective radii in points. A maximized or full-screen window has square corners.
  double corner_radius, corner_hit_r;
  int host_brush_enabled;  // HWND opt-in, kept across material changes
  int backdrop_host;  // clipped lower target instead of the window-wide DWM material
  int backdrop_rect_on;  // clipped lower-target rect requested via set_window_backdrop_rect
  int backdrop_rect_dirty;  // rect geometry updated while hidden/deferred and not yet pushed to DComp
  int backdrop_rect_visible;  // last reconciled effective visibility (visible && !iconic && !suspended && non-empty)
  double backdrop_rect[5];  // logical x, y, w, h, radius in points
  HWND backdrop_root_hwnd;  // last GA_ROOT opted into DWMWA_USE_HOSTBACKDROPBRUSH for embedded child
  // the kind the app last set and the host took (0: none), put back when the material can show again
  int backdrop_want;
  // a material and corner sync is posted to the window (WM_MB_PANEL_SYNC), not run in the renderer's frame
  int panel_dirty;
  // kept warm while hidden (its spec's "keepWarm"): its hide trims nothing (mb_render_set_keep_warm)
  int keep_warm;
  // the app closed it (mb_host_windows op 3): its tree let go of already, out of sight at once (cloaked), drawn and
  // presented no more, till its WM_CLOSE is taken and it is destroyed (win_slot_fresh clears it)
  int closing;
  // an external close queued an async MB_OUTSIDE_WINDOW for this slot; held until told_between drains it (or op 3
  // cancels it) so win_open never reuses this wid before the app clears the previous window's state
  int close_tell_pending;
  unsigned close_tell_gen;
  // External-process foreground HWND captured before focusing a floating panel, restored on hide/close if panel still owns focus.
  HWND restore_fg;
  // created with WS_EX_NOREDIRECTIONBITMAP (no GDI redirection bitmap; DWM backdrop needs no -1 frame extension)
  int no_redir;
  // native backdrop material active on this window (0: none, 1..5: WindowBackdrop)
  int backdrop;
  // what the app opened it as (mb_host_windows' 1, its spec; the first's, window_setup): its role (its place and size
  // kept under it as it closes, a second of the role set down and to the right of the one before), when it opened,
  // its least size (points) and whether its top row is the app's (an inset window: WM_NCCALCSIZE and the rest)
  MbRoleSize size_role;
  int tray_menu;
  int opened;
  double min_w, min_h;
  int inset;
  int top_inset_px, normal_top_inset_px;
  int top_inset_dirty, top_inset_composed;
  // filling its monitor (mb_host_set_full_screen): its place, styles and frame before, put back as it comes out
  int full_screen;
  WINDOWPLACEMENT saved_place;
  LONG_PTR saved_style, saved_ex_style;
  // the last press in its top row that asked to drag it (mb_host_window_drag): when and where, for the second of a
  // double click there, its own (a press in another window is no first half of it); the move itself begun once the
  // app's handling of the press is over (WM_MB_DRAG: Windows' move is a loop of its own, which draws frames as it goes)
  DWORD drag_time;
  POINT drag_at;
  POINT drag_down_at;
  int has_drag_down_at;
  int drag_state;
  unsigned int drag_gen;
  // per-window back navigation enabled state
  int back_on;
  // when this window's previous continuous app frame began (-1: none)
  double last_begin;
  // mb_now_ms() of this window's next paced frame (-1: none) and its idle timer sleep margin (ms)
  double paced_at;
  double paced_margin;
  // a visual frame or adaptive step deferred while this window was away (hidden/minimized/locked/display-off/occluded)
  int deferred_frame;
  // whether this top-level window's visible client rect is 100% covered by opaque windows above it in Z-order
  int occluded;
  // whether this window visibly presented (S_OK) or succeeded in submitting (incl. OCCLUDED) in this frames_round()
  int presented_this;
  int submitted_this;
  int present_retries;
  // mb_now_ms() before which a refused uncloak is not tried again (-1: none; win_reveal.h mb_win_uncloak_waits)
  double uncloak_retry_at;
  // cached GDI solid brush matching this window's latest opaque clear color so any exposed GDI strip during DComp
  // live resize matches the theme background instead of an uninitialized black redirection surface
  COLORREF bg_color;
  int has_bg;
  HBRUSH bg_brush;
  // whether WM_MB_RESIZE_PACE is already queued to pace DWM after SetWindowPos finishes
  int resize_pace_posted;
  // live-resize state inside WM_ENTERSIZEMOVE..WM_EXITSIZEMOVE so exit reconciles bucketed swap chains,
  // pure titlebar moves keep normal caching, and WM_TIMER avoids stealing vblanks during active drag
  int resized_in_loop;
  double last_resize_ms;
  double resize_start_ms;
  int resize_frames;
  uint32_t resize_rb_start;
  double resize_max_set_ms;
  double resize_max_frame_ms;
  double resize_max_present_ms;
  double resize_max_pace_ms;
  // Per-surface embedded child state (distinct from top-level windows opened via win_open in the same process).
  int is_embedded_child;
  // an embedded surface being detached by the host (mb_embed_detach): its close never told back to it
  int embed_detaching;
  // an embedded surface's flags (embed_flags.h: MB_EMBED_NON_ACTIVATING, MB_EMBED_CLICK_THROUGH), known ones only; 0
  // for every window of the app's own (mb_embed_attach_ex, mb_embed_set_flags; win_slot_fresh clears them)
  int embed_flags;
  // the buttons (embed_flags.h MB_EMBED_BTN_*) whose press, the canvas's or a web view's, click-through turned on
  // cancelled: their up swallowed, whenever it comes, before it reaches either (wndproc_here's entry)
  int embed_up_suppress;
  int ready_for_sync_resize;
  double embed_resize_reconcile_at;
  // Synchronous single-surface present requested by mb_embed_present_now().
  int present_now;
  int present_now_ok;
  // Headless DXGI shared-texture embedded surface (no child HWND; rendered offscreen into KeyedMutex textures).
  int is_embedded_texture;
  // Registered top-level capture owner HWND + thread ID for embedded surfaces (mb_embed_set_capture_owner).
  HWND capture_owner;
  DWORD capture_owner_tid;
  int ext_pw;
  int ext_ph;
  int ext_visible;
  int ext_focused;
  // an embedded surface's size in pixels as it was attached: what its first frame is built at while it has none
  // (draw_frame_here), its own or its host's window's
  int attached_pw, attached_ph;
  // an embedded surface's: a frame asked for from outside that it has not built (outside_owe), and how often it builds
  // them while off the screen (away_frames.h)
  int outside_owed;
  MbAwayFrames away_frames;
  uint64_t live_gen;
  // the host's receipt of its next frame presented (mb_embed_request_presented, an embedded child's: embed_receipt.h)
  MbReceipt receipt;
  // its receipt's retry, apart from the frames' pacing (paced_at): when (mb_now_ms(); 0 none), and whether its last
  // receipt frame was submitted unseen (occluded, its root window minimized, it hidden), its retry then asking whether
  // it would be seen (win_receipt_shown) before a frame is drawn again (embed_tick_internal)
  double receipt_retry_at;
  int receipt_occluded;
  // it made ready to be shown (mb_embed_prepare_show: embed_prepare.h), and what is drawn of it for that (mb_now_ms())
  MbPrepare prepare;
  MbPrepareDraw prepare_draws;
  // Windows about to show it (its WM_SHOWWINDOW), its frame drawn first: what tell_state asks of the window is not so yet
  int showing;
  int show_drawn;  // drawn so for the showing under way (its position change yet to come)
  // held to a point of itself meanwhile (embed_hold_shown), and the region the host had given it (NULL none)
  int show_held;
  HRGN show_rgn;
  // an embedded child off the screen that owes a frame (deferred_frame): when it is next looked at (mb_now_ms(); 0
  // none), should nothing tell that it is back (win_embed_sched.h mb_win_embed_owed_look)
  double owed_look_at;
  // a held window's present the renderer backed off: till when (mb_now_ms(); 0 none) its frames are held back from the
  // rounds, cleared only at the loop's pass (win_reveal.h mb_win_on_present_result_ex, mb_win_backoff_tick)
  double present_backoff_until;
  // the system's own hover tip over it (@hostapi.system_tip: win_system_tip.h)
  MBWinTip tip;
  // Framework-owned fullscreen overlay window (`{"overlay":true,"coverOf":wid,"below":wid?}`):
  // excluded from front/focus, role-size memory, drop target registration, and accessibility.
  int is_overlay;
  // what its frames asked for glyphs the atlas refused (mb_text_window)
  mb_text_refusals refusals;
} WinSlot;
// (each beside the first made fresh as it opens: win_slot_fresh)
typedef char mb_win_key_fits_wid[(MB_WINS <= (1 << MB_WIN_KEY_WID_BITS)) ? 1 : -1];
static unsigned win_close_gen_next = 1;
static WinSlot win_slots[MB_WINS] = {{.top_inset_dirty = 1, .scale = 1, .window_content_zoom = 1.0, .last_begin = -1.0, .paced_at = -1.0, .paced_margin = 0.0, .embed_resize_reconcile_at = -1.0, .uncloak_retry_at = -1.0}};
static WinSlot *ws = &win_slots[0];
static int win_active;  // the window in place (0, the first, between frames and input)
// per-window back navigation
static int go_back(void) {
  if (!back_cb || !ws || !ws->back_on) return 0;
  back_cb(win_active, 2, 0, 1, 0);
  return 1;
}
static int badge_now_app = 0;
static int badge_worker_started = 0;
static UINT taskbar_button_made = 0;
static int win_has_taskbar_button(int wid, HWND h) {
  if (!h) return 0;
  if (wid >= 0 && wid < MB_WINS && win_slots[wid].clear) return 0;
  if (GetWindowLongW(h, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) return 0;
  return 1;
}
static void allow_taskbar_button_msg(HWND h) {
  if (h && taskbar_button_made) ChangeWindowMessageFilterEx(h, taskbar_button_made, MSGFLT_ALLOW, NULL);
}
static void win_bg_free(WinSlot *w) {
  if (w->bg_brush) {
    DeleteObject(w->bg_brush);
    w->bg_brush = NULL;
  }
  w->has_bg = 0;
}
static BYTE win_bg_byte(double v) {
  if (!(v > 0.0)) return 0;
  if (v >= 1.0) return 255;
  return (BYTE)lround(v * 255.0);
}
static void win_bg_set(WinSlot *w, double r, double g, double b) {
  if (w->clear) return;
  COLORREF c = RGB(win_bg_byte(r), win_bg_byte(g), win_bg_byte(b));
  if (w->has_bg && w->bg_color == c && w->bg_brush) return;
  HBRUSH nb = CreateSolidBrush(c);
  if (!nb) return;
  if (w->bg_brush) DeleteObject(w->bg_brush);
  w->bg_brush = nb;
  w->bg_color = c;
  w->has_bg = 1;
}
static uint64_t g_win_slot_gen = 1;
static void win_slot_fresh(WinSlot *w) {
  if (w->backdrop_host) mb_win_panel_backdrop_release(w->h);
  if (w->show_rgn) DeleteObject(w->show_rgn);  // (gone while it was held: its host's region, given back to nothing)
  win_bg_free(w);
  mb_win_tip_free(&w->tip);
  mb_hit_rects_free(&w->hit_rects);
  memset(w, 0, sizeof *w);
  w->top_inset_dirty = 1;
  w->scale = 1;
  w->window_content_zoom = 1.0;
  w->last_begin = -1.0;
  w->paced_at = -1.0;
  w->paced_margin = 0.0;
  mb_wake_slots_drop(&wakes, (int)(w - win_slots));
  w->embed_resize_reconcile_at = -1.0;
  w->uncloak_retry_at = -1.0;
  w->live_gen = g_win_slot_gen++;
}
static void reset_all_last_begin(void) {
  for (int k = 0; k < MB_WINS; k++) win_slots[k].last_begin = -1.0;
  mb_render_pace_stopped();
}
static int win_of(HWND h) {
  if (!h) return -1;
  for (int k = 0; k < MB_WINS; k++)
    if (win_slots[k].h == h) return k;
  return -1;
}
void mb_host_request_frame(void);
static void win_sr_invalidate(void);
static int looked_at_run(void);
static MbWinSuspend win_suspend;
static int win_render_suspended(void) { return !looked_at_run() && mb_win_suspend_active(&win_suspend); }
static inline int win_slot_live(const WinSlot *w) {
  return w && (w->h != NULL || w->is_embedded_texture != 0);
}

void mb_host_request_frame_win(int wid);
// A wake met (wake_slots.h): its own window's frame asked, the run's every window's.
static void wake_met(int k, void *ctx) {
  (void)ctx;
  if (k == MB_WAKE_LOOSE) mb_host_request_frame();
  else mb_host_request_frame_win(k);
}
// As an embedded run's tick meets it: an open window's its own frame; the run's (asked where no window was in place,
// an embedded run's window 0 having no view), every open window's beside the first.
static void embed_wake_met(int k, void *ctx) {
  (void)ctx;
  for (int j = 1; j < MB_WINS; j++) {
    if ((k == MB_WAKE_LOOSE || k == j) && win_slot_live(&win_slots[j])) win_slots[j].want_frame = 1;
  }
}
// Whether window `wid`'s receipt frame would now be seen, asked without drawing: not while it is off the screen
// (win_slot_away), else its swap chain's test (mb_render_present_test: 1 shown, 0 occluded, -1 cannot say).
static int win_slot_away(const WinSlot *w);
static int win_receipt_shown(int wid) {
  if (win_slot_away(&win_slots[wid])) return 0;
  return mb_render_present_test(wid);
}
// Window `wid` beside the first, open and not being closed (op 3: its tree let go of, cloaked, its WM_CLOSE to come):
// what the app does to a window by its id, and the frames, act on none other. NULL where it is none such.
static WinSlot *win_slot_open(int wid) {
  if (wid <= 0 || wid >= MB_WINS) return NULL;
  WinSlot *s = &win_slots[wid];
  return s->h && !s->closing ? s : NULL;
}
// A framework overlay window (win_open_overlay): the app's generic window APIs act on none such (as macOS).
static int win_slot_is_overlay(int wid) { return wid > 0 && wid < MB_WINS && win_slots[wid].is_overlay; }

// Window `h` minimized, itself or, a child, by its root window: that leaves the child as visible as it was
// (IsWindowVisible), not minimized itself, and tells it nothing.
static int win_hwnd_minimized(HWND h) {
  if (IsIconic(h)) return 1;
  HWND root = GetAncestor(h, GA_ROOT);
  return root && root != h && IsIconic(root);
}
// Window `w` off the screen: hidden (itself or an ancestor), minimized (win_hwnd_minimized), of no size, wholly covered,
// or the display off. The one word on it: no frame is drawn for it then, its receipt not counted, the frame it is asked
// owed (deferred_frame) till it is back.
static int win_slot_away(const WinSlot *w) {
  if (!win_slot_live(w)) return 1;
  if (w->is_embedded_texture) {
    return mb_win_window_away(w->ext_pw, w->ext_ph, w->ext_visible != 0, 0, win_render_suspended());
  }
  RECT rc;
  GetClientRect(w->h, &rc);
  return (mb_win_window_away(rc.right, rc.bottom, IsWindowVisible(w->h) != 0, win_hwnd_minimized(w->h),
                             win_render_suspended()) ||
          (!looked_at_run() && !w->is_embedded_child && w->occluded))
             ? 1
             : 0;
}
// Window `wid` put in place: its slot and its drawing.
static void win_use(int wid) {
  if (wid == win_active || wid < 0 || wid >= MB_WINS || (wid > 0 && !win_slot_live(&win_slots[wid]))) return;
  win_active = wid;
  ws = &win_slots[wid];
  mb_render_use(wid);
}
// The window in place before put back (the first where it has closed meanwhile).
static void win_put_back(int wid) {
  if (wid > 0 && !win_slot_live(&win_slots[wid])) wid = 0;
  win_use(wid);
}
// the window being made (CreateWindowExW: its first messages, before its HWND is known), -1 none; the windows' class
static int win_making = -1;
// guard focus callbacks before renderer is ready
static int render_ready;
static int embed_mode;
static HWND embed_msg_hwnd;
static HWND embed_sys_hwnd;
static HPOWERNOTIFY embed_sys_power_notify;
static int embed_sys_wts_registered;
static mb_unhandled_key_handler_fn embed_unhandled_key_handler_cb;
static void *embed_unhandled_key_handler_ctx;
// What is posted to the app (a wake, a call, a word from outside: from any thread) before its first window is made (as
// mb_host_run makes it, after the app's first tree; or the embedded run's message window): held in order and posted to
// the window as it is made (pre_hand_on), ahead of all posted after. A wake, a state to tell, a pick read, the network
// changed, a quit: one held is as good as many (first_window.h's `same`), so a thread waking the app in a loop holds
// one. A call is never let go of: past MB_HELD_MOST held, it is refused (its 0: the caller takes back what it gave,
// as for a window there that took no message), and what else comes makes room by letting the oldest that is not a
// call go, said on stderr once. Made no sooner for any of it: an app that posts nothing starts as it always has.
static SRWLOCK pre_lock = SRWLOCK_INIT;
static int pre_open = 1;  // (till the window is made: what is posted is held)
static mb_held_msgs pre_held;
static int post_same(UINT msg);  // (one held as good as many: a wake, a state to tell, a pick read, ...)
static int post_kept(UINT msg);  // (never let go of: a call)
static int post_app(UINT msg, WPARAM wp, LPARAM lp) {
  AcquireSRWLockExclusive(&pre_lock);
  if (pre_open) {
    int got = mb_held_push(&pre_held, msg, (uintptr_t)wp, (intptr_t)lp, post_same(msg), post_kept(msg));
    unsigned dropped = pre_held.dropped;
    ReleaseSRWLockExclusive(&pre_lock);
    static volatile LONG refused_said;
    if ((got == MB_HELD_MADE_ROOM && dropped == 1) ||
        (got == MB_HELD_REFUSED && InterlockedCompareExchange(&refused_said, 1, 0) == 0))
      fprintf(stderr, "window: more than %d posted to the app before its window was made: %s\n", MB_HELD_MOST,
              got == MB_HELD_REFUSED ? "refused (all held are calls, kept)" : "the oldest that is not a call let go");
    return got != MB_HELD_REFUSED;
  }
  ReleaseSRWLockExclusive(&pre_lock);
  return PostMessageW(hwnd, msg, wp, lp) != 0;
}
// (the window made, what was held handed to it: what is posted goes to it now)
static int post_ready(void) {
  AcquireSRWLockShared(&pre_lock);
  int ready = !pre_open;
  ReleaseSRWLockShared(&pre_lock);
  return ready;
}
// An entry that needs the first window itself, asked before mb_host_run has made it (a window opened beside it, the
// monitor it is on, the clipboard it owns): refused, said on stderr (1); the window there (or an embedded run's), 0.
static int first_refused(const char *what) {
  if (hwnd || embed_mode) return 0;
  fprintf(stderr, "window: %s before the app's window was made: refused\n", what);
  return 1;
}
// What the app says of its first window before it is made (first_held), done as it is shown (first_said_done).
static mb_first_said first_said;
static WCHAR *first_title_said;
static char *first_tip;
static int64_t first_tip_len;
static double first_tip_box[4], first_frame_box[4];
static int first_full_screen_said, first_level_said, first_ignores_said, first_exclude_capture_said;
static double *first_hit_rects_said;
static int first_hit_rects_count;
static int win_sync_raw_mouse(void);
// Whether window `s` passes some clicks through by where they fall: click regions said (window_set_hit_rects) or the
// outside of its rounded corners (corner_hit_r).
static inline int win_hit_region(const WinSlot *s) { return s->hit_rects.active || s->corner_hit_r > 0.0; }
static void win_hit_rects_refresh_slot(WinSlot *s);
static void win_hit_rects_refresh_all(void);
static int win_apply_ignores_mouse(WinSlot *s);
static int first_held(void);
static int first_said_done(int after, int show);
// (how the first window is first shown where it was hidden as the run made it: minimized or zoomed as said before it
// was made; taken by the first bring_back, win_life.h, whichever way it is brought; 0: as ever)
static int first_show_cmd;
void mb_host_window_act(int32_t what);
int32_t mb_host_full_screen(void);
void mb_host_wake_after(double ms);
// (the window made, `h`: what is posted goes to it from now on, what was held posted to it first, in order; the window
// set and the hold emptied under the one lock, so nothing posted meanwhile goes ahead of what was held)
static mb_held_msg pre_taken[MB_HELD_MOST];
static void pre_hand_on(HWND h) {
  AcquireSRWLockExclusive(&pre_lock);
  hwnd = h;
  int n = mb_held_take_all(&pre_held, pre_taken);
  for (int i = 0; i < n; i++) PostMessageW(hwnd, pre_taken[i].msg, (WPARAM)pre_taken[i].wp, (LPARAM)pre_taken[i].lp);
  unsigned dropped = pre_held.dropped;
  pre_open = 0;
  ReleaseSRWLockExclusive(&pre_lock);
  if (n || dropped)
    fprintf(stderr, "window: %d posted to the app before its window was made handed to it (%u let go)\n", n, dropped);
}
static MbWinEmbedSched embed_sched;
static volatile LONG embed_outside_wake_posted;
static volatile LONG embed_rel_wake_posted;
#define MB_EMBED_TIMER_ID 2
// a receipt told by a timer of the embed message window where its message could not be posted (presented_post)
#define MB_PRESENTED_TIMER_ID 3
#define MB_PREPARE_TIMER_ID 5  // (4: MB_CLOAK_RETRY_TIMER_ID)
static void embed_sync_timer(int force_rearm);
static int embed_drain_deferred_releases(void);
static void presented_tell(void);
static void embed_schedule_wake(void) {
  if (!embed_mode) return;
  if (mb_win_embed_should_post_wake(&embed_sched, embed_msg_hwnd != NULL)) {
    if (!PostMessageW(embed_msg_hwnd, WM_APP, 0, 0)) {
      mb_win_embed_wake_failed(&embed_sched);
    }
  }
}
static WCHAR win_class[300];
static mb_window_key_fn window_key;

void mb_host_set_window_zoom(double zoom) {
  if (zoom > 0) ws->window_content_zoom = zoom;
}
void mb_host_set_window_key(mb_window_key_fn f) { window_key = f; }
static mb_browser_popup_fn browser_popup;
void mb_host_set_browser_popup(mb_browser_popup_fn f) { browser_popup = f; }
int32_t mb_host_browser_popup(int32_t opener, int32_t child, const char *json) {
  return browser_popup ? browser_popup(opener, child, json) : 0;
}
void mb_host_set_key_physical(mb_key_physical_fn f) { key_physical = f; }
void mb_host_set_pinch(mb_pinch_fn f) { (void)f; }
int32_t mb_host_window_key(int32_t wid, int32_t code, int32_t mods) {
  if (!window_key || wid < 0 || wid >= MB_WINS || (wid > 0 && !win_slot_live(&win_slots[wid]))) return 0;
  int back = win_active;
  win_use(wid);
  int32_t taken = window_key(wid, code, mods);
  win_put_back(back);
  return taken;
}
static const char *script;
static const wchar_t *shot_dir;
// The window as the app asks for it (@hostapi.window_setup)
static double setup_w, setup_h, setup_min_w, setup_min_h;
// An inset window (@hostapi.window_setup's inset): no title bar of the system's, the app's top row its title bar, the
// window's buttons the app's to draw (@ui's window_keys_own; each window's: WinSlot's snap_*)
static int setup_inset;
static int setup_backdrop;
static int win_supports_backdrop(void);
static int win_apply_backdrop(int wid, int kind);
// a message posted from outside (mb_post_wake), a stream shown by its layer that said something (mb_app_streamed:
// wParam its id), each told the app between frames, which asks for a frame only where something is left for one
enum { WM_MB_DRAG = WM_APP + 6, WM_MB_POSTED = WM_APP + 7, WM_MB_STREAMED = WM_APP + 8, WM_MB_CALL = WM_APP + 9,
       WM_MB_CAUGHT_KEY = WM_APP + 10, WM_MB_PICKED = WM_APP + 11, WM_MB_TOLD = WM_APP + 12,
       WM_MB_CAUGHT_KEY_UP = WM_APP + 13,
       WM_MB_RESIZE_PACE = WM_APP + 14,
       WM_MB_OCC_CHECK = WM_APP + 16, WM_MB_PANEL_SYNC = WM_APP + 17,
        WM_MB_PRESENTED = WM_APP + 18, WM_MB_CAUGHT_PHYS = WM_APP + 19,
        WM_MB_PREPARE = WM_APP + 20 };  // (win_life.h has 1 to 5 and 15, win.h 4)
#define WM_MB_CAUGHT_KEY_UP WM_MB_CAUGHT_KEY_UP
static void mb_app_picked(void);  // a pick read on its thread: the app told between frames (WM_MB_PICKED)
static int frames_drawn;
static int sizing;      // inside the modal move/size loop, where our loop does not run
static int sizing_win = -1;

// a reading of the performance counter in ms: the clock of mb_host_now (and of a pointer's own time, which Windows
// gives in its counts)
static double qpc_ms(LONGLONG count) {
  static LARGE_INTEGER freq;
  if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
  return (double)count * 1000.0 / (double)freq.QuadPart;
}

static double mb_now_ms(void) {
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return qpc_ms(t.QuadPart);
}
#include "start_marks.h"  // INVAR_START_MARKS: a start's stages said (on mb_now_ms's clock)

// How much later than its time the frame before reached the screen (mb_host_frame_late, as the Apple hosts and
// Android say it): a frame begun right after the one before (the frames running on: Present waits for the display's
// frame) more than the display's frame after it, that one was late by as much; the first after the loop waited for
// what came next, or a scripted run's, none.
static double frame_late;

// the frame (ms) of the display the window in place is on (as many of its beats as mb_render_pace waits)
static double display_period(void) {
  double vblank, ms = mb_render_beat_ms(&vblank);
  return ms > 0.0 ? ms * mb_frame_beats() : 1000.0 / 60.0;
}

// the time of the pointer's event being delivered (mb_host_event_time): a finger's own, -1 none said
static double event_t = -1;

static void send_text(int kind, const WCHAR *s, int n, int a, int b) {
  moonbit_string_t out = moonbit_make_string_raw(n);
  if (n) memcpy(out, s, (size_t)n * sizeof(WCHAR));
  mb_cb.text(win_active, kind, out, a, b);
}

static void run_script_step(int step);
static void ime_place(void);

static void window_for_client(RECT *r, UINT dpi, int inset);
static void window_for_client_top(RECT *r, UINT dpi, int inset, int top_px);
static int win_normal_top_inset(const WinSlot *w);
static int win_refresh_top_inset(WinSlot *s);

// How thick the system's frame is at the window's top (its resize border with its padding), in pixels: what a
// maximized window has past the screen's edge, and the band an inset window is resized by at its top
static int frame_top(HWND h) {
  UINT dpi = GetDpiForWindow(h);
  return GetSystemMetricsForDpi(SM_CYFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
}

// How the pointer stands on the app's maximize button (snap_state), told the app at once as it changes
static void snap_set(int state) {
  if (state == ws->snap_state) return;
  ws->snap_state = state;
  ws->want_frame = 1;
}
double mb_host_mem_bytes(void);


static mb_outside_fn outside_cb;  // who is told as what the host does for the app is done (mb_host_set_outside)
static void device_tell(mb_outside_fn tell);  // win_device.h: the clipboard's reads done
static void pick_tell(mb_outside_fn tell);    // win_files.h: the picks read
static void update_tell(mb_outside_fn tell);  // win_update.h: how an update goes
static void update_commit_health_once(void);
static void update_mark_powering_off(void);
static void update_on_quit(void);
static int update_startup_check(void);
static int window_hidden = 0;
// Hide to tray (@hostapi.set_hide_to_tray): the first window minimized goes to the icon in the notification area,
// off the taskbar (win_life.h win_minimize_to_tray); only while that icon is there (win_can_hide_to_tray).
static int hide_to_tray_enabled = 0;
static int tray_hidden = 0;  // the first hidden to the icon: brought back where it can be reached should the icon go
static int win_can_hide_to_tray(void);

// While the window is not shown (minimized, put away to the notification area: win_life.h), the app goes on as what
// comes from outside asks (a message posted: the core's words, the system's say; an outside wait done: mb_app_wake; a
// page's words, a site's request, a view's word: mb_views_waiting),
// its frame built at the window's last size and nothing presented: what to show then is the app's (a notification of
// what the core said); what it asks for itself (a motion's frames, its timers) waits till it is shown again, when
// what is owed is drawn at once. An embedded surface's are asked of it alone (outside_owed: another's frame does not
// take them), and it is built once with none asked: a host may keep one hidden from the start, its web page to be ready
// as it is shown.
static int outside_asked;  // a frame asked for from outside since the last one
// what comes from outside is being told the app (outside_cb): a frame it asks an embedded surface for is from outside
static int outside_telling;
static void outside_owe(WinSlot *w) {
  if (embed_mode && outside_telling) w->outside_owed = 1;
}

// What came from outside told the app between frames (ui's messages_between, streams_said): it takes what changes
// nothing drawn as it comes, and asks for a frame (as from outside: one built while the window is away) only where
// something is left for one. Before the app has said who is told: a frame, which takes it.
static void told_between(int kind, int id) {
  if (kind == MB_OUTSIDE_WINDOW) {
    int wid = mb_win_key_wid(id);
    unsigned gen = mb_win_key_gen(id);
    if (wid <= 0 || wid >= MB_WINS ||
        !mb_win_close_tell_valid(wid, gen, win_slot_live(&win_slots[wid]),
                                 win_slots[wid].close_tell_pending, win_slots[wid].close_tell_gen)) {
      return;
    }
    win_slots[wid].close_tell_pending = 0;
    id = wid;
  }
  if (!outside_cb) {
    ws->want_frame = 1;
    outside_asked = 1;
    return;
  }
  int was = ws->want_frame;
  ws->want_frame = 0;
  outside_telling++;
  outside_cb(kind, id, 0);
  outside_telling--;
  // re-arm frame if posted events remain pending
  if (kind == MB_OUTSIDE_POSTED && mb_post_pending()) {
    ws->want_frame = 1;
    outside_asked = 1;
  }
  if (ws->want_frame) outside_asked = 1;
  ws->want_frame |= was;
}

// The picks read since the app was last told, told now, between frames (pick_tell, each with how it went): what was
// picked taken into what reads it as it comes (ui's outside_take), a frame asked for only where something reads it.
static void picks_between(void) {
  if (!outside_cb) {
    ws->want_frame = 1;
    outside_asked = 1;
    return;
  }
  int was = ws->want_frame;
  ws->want_frame = 0;
  outside_telling++;
  pick_tell(outside_cb);
  outside_telling--;
  if (ws->want_frame) outside_asked = 1;
  ws->want_frame |= was;
}
static int presenting = 1;  // the frame under way is put on the screen
static int frame_depth;     // inside the app's frame (mb_cb.frame): no receipt told there (presented_tell)
static int size_sync_wid = -1;  // the window whose discrete change of size its WM_SIZE is drawing (win_size_sync)
static int presented_deferred;  // a receipt's message came inside a frame or a tick: posted again as it ends
static int presented_posted;    // a receipt's message (or its timer) on its way: none posted again till it comes
// (a receipt's word neither posted nor set as a timer: tried again at this time by the embed timer, 0 none)
static double presented_retry_at;
static void presented_post(void);
static void prepare_look(void);
static void prepare_gone(int wid);
static void prepare_drop_all(void);
static void embed_draw_as_shown(int wid);
static int embed_let_go_shown(int wid, int composed);

static double win_scale(HWND h) {
  const char *s = invar_getenv("INVAR_SCALE");
  if (s && *s) {
    double v = atof(s);
    if (v > 0) return v;
  }
  UINT dpi = h ? GetDpiForWindow(h) : 0;
  return dpi ? dpi / 96.0 : 1.0;
}

static int win_sync_scale(HWND h) {
  if (!h || !ws) return 0;
  double cur = win_scale(h);
  if (cur == ws->scale) return 0;
  ws->scale = cur;
  ime_place();
  mb_views_rescale();
  return 1;
}

static int win_apply_backdrop_rect(int wid);
static void win_sync_backdrop_rect(int wid, WinSlot *w);
static void win_reconcile_backdrop_rect_slot(int wid, WinSlot *w);
static void win_reconcile_backdrop_rects(void);

static void win_sync_panel(int wid, WinSlot *w) {
  if (!w->h) return;
  if (w->corner_radius > 0.0) {
    double radius = mb_win_corner_reported(0, 1, IsZoomed(w->h), w->full_screen, w->corner_radius, mb_render_composed(wid));
    float px = (float)(radius * w->scale);
    mb_render_set_corner_radius(wid, px);
    if (w->backdrop_host && !w->backdrop_rect_on) {
      RECT c;
      if (GetClientRect(w->h, &c)) mb_win_panel_backdrop_resize(w->h, c.right, c.bottom, px);
    }
    if (w->corner_hit_r != radius) {
      w->corner_hit_r = radius;
      win_hit_rects_refresh_slot(w);
      (void)win_sync_raw_mouse();
    }
  }
  if (w->backdrop_rect_on) win_sync_backdrop_rect(wid, w);
}

static int win_backdrop_available(int wid);
static uint64_t win_panel_dev_gen;

// Run on the window's own message loop: the material taken off while it cannot show (want kept) and put back once
// it can, the corners made to match.
static void win_panel_resync(int wid) {
  WinSlot *w = &win_slots[wid];
  w->panel_dirty = 0;
  if (!w->h || w->closing) return;
  int was_host = w->backdrop_host;
  win_refresh_top_inset(w);
  uint64_t gen = mb_render_device_gen();
  if (gen != win_panel_dev_gen) {
    win_panel_dev_gen = gen;
    mb_win_panel_backdrop_invalidate_support();
  }
  win_sync_panel(wid, w);
  switch (mb_win_backdrop_resync(w->backdrop_want, w->backdrop, win_backdrop_available(wid))) {
    case -1: win_apply_backdrop(wid, 0); break;
    case 1: win_apply_backdrop(wid, w->backdrop_want); break;
  }
  if (w->backdrop_rect_on) (void)win_apply_backdrop_rect(wid);
  if (w->backdrop_host != was_host) {
    w->want_frame = 1;
    if (embed_mode) embed_schedule_wake();
  }
}

// Called from the renderer as a surface's composition or the device changes: only noted, run by WM_MB_PANEL_SYNC.
static void win_panel_changed(int wid) {
  if (wid < 0 || wid >= MB_WINS) return;
  WinSlot *w = &win_slots[wid];
  if (!w->h || w->closing || w->panel_dirty) return;
  w->panel_dirty = 1;
  if (!PostMessageW(w->h, WM_MB_PANEL_SYNC, 0, 0)) w->panel_dirty = 0;
}

// The app set a material (kind) and the host took it: kept to put back, the renderer telling this window of changes.
static void win_backdrop_wanted(int wid, int kind) {
  win_slots[wid].backdrop_want = kind;
  if (kind) mb_render_set_panel_changed(wid, win_panel_changed);
}

static void win_sync_scale_for_input(HWND h) {
  if (win_sync_scale(h)) {
    if (win_slot_away(ws)) ws->deferred_frame = 1;
    else {
      ws->want_frame = 1;
      if (embed_mode) embed_schedule_wake();
    }
  }
}

// A frame drawn: a scripted run's steps (INVAR_SCRIPT) go by the first window's.
static void frame_counted(void) {
  if (win_active != 0) return;
  frames_drawn++;
  if (script) run_script_step(frames_drawn);
}

static int frame_waits_for_flight(void);
// frames the app built, and frames held to what is in flight (not built), since the last INVAR_FLIGHT_TRACE line
static int flight_built, flight_held;
static int flight_built_w[MB_WINS], flight_held_w[MB_WINS];
// The run's first frame begun, the first window's: a native view opened before it (in the app's first tree) is made
// once that frame is done (win_views.cpp mb_views_after_first_frame), after the window is shown and drawn; one opened
// in it or after (a before-frame hook's, a handler's) at once, as always.
static int first_frame_begun, first_frame_done;
int mb_app_first_frame_begun(void) { return first_frame_begun || embed_mode; }
static void after_first_frame(void) {
  if (first_frame_done || win_active != 0) return;
  first_frame_begun = first_frame_done = 1;
  mb_views_after_first_frame();
}
static void after_first_frame_call(void *arg) {
  (void)arg;
  after_first_frame();
}

// A surface away (hidden, an ancestor hidden, zero-sized, suspended, its root minimized) with a receipt still asked: no
// frame of it presented, and what shows it again may tell this window nothing (an ancestor shown by the host, a sibling
// moved off it). Its receipt's retry asks, a back-off on and again till it is seen, whether it would be (win_receipt_shown,
// nothing drawn meanwhile), and asks the frame once it is.
static void receipt_probe_while_away(WinSlot *w) {
  if (!mb_receipt_win_surface(w->is_embedded_child, w->is_embedded_texture) || !w->receipt.want) return;
  w->receipt_occluded = 1;
  double at = mb_now_ms() + MB_WIN_RETRY_BACKOFF_MS;
  if (w->receipt_retry_at <= 0.0 || at < w->receipt_retry_at) w->receipt_retry_at = at;
  // (the embed timer set to it: by the tick this frame is in as it ends, else a wake now)
  if (embed_mode) embed_schedule_wake();
}

int mb_app_top_inset_px(int wid) {
  return wid >= 0 && wid < MB_WINS ? win_slots[wid].top_inset_px : 0;
}

static int win_refresh_top_inset(WinSlot *s) {
  int wid = (int)(s - win_slots);
  int embedded = s->is_embedded_child || s->is_embedded_texture;
  int eligible = s->h && s->inset && !s->full_screen && !s->clear && !embedded;
  int composed = mb_render_composed(wid);
  int zoomed = s->h && IsZoomed(s->h);
  UINT border = 0;
  int ok = eligible && composed && !zoomed && SUCCEEDED(DwmGetWindowAttribute(
      s->h, MB_DWMWA_VISIBLE_FRAME_BORDER_THICKNESS, &border, sizeof border));
  int px = mb_win_inset_top_border_px(s->inset, s->full_screen, zoomed, s->clear, embedded, composed, border, ok);
  s->top_inset_dirty = 0;
  s->top_inset_composed = composed;
  if (!zoomed && !s->full_screen) s->normal_top_inset_px = px;
  if (s->top_inset_px != px) {
    s->top_inset_px = px;
    mb_win_tip_rescale(&s->tip, s->h, s->scale, px);
  }
  return s->top_inset_px;
}

static int win_top_inset_now(WinSlot *s) {
  if (s->top_inset_dirty || mb_render_composed((int)(s - win_slots)) != s->top_inset_composed)
    return win_refresh_top_inset(s);
  return s->top_inset_px;
}

static void draw_frame_here(void) {
  // (a window the app closed: nothing of it drawn or presented, nor waited for, as its WM_CLOSE comes)
  if (ws->closing) {
    ws->want_frame = 0;
    return;
  }
  // (a receipt asked before the frame begins is this frame's to tell; one asked in it, the next's: snapshot below)
  ws->receipt.armed = 0;
  int pw = 0, ph = 0;
  int top_in = win_top_inset_now(ws);
  int iconic = 0;
  if (ws->is_embedded_texture) {
    pw = ws->ext_pw;
    ph = ws->ext_ph;
  } else {
    RECT rc;
    GetClientRect(ws->h, &rc);
    pw = rc.right;
    ph = rc.bottom > top_in ? rc.bottom - top_in : 0;
    iconic = IsIconic(ws->h) != 0;
  }
  ws->want_frame = 0;
  ws->paced_at = -1.0;
  ws->paced_margin = 0.0;
  // (what a page or a site said, a view's word: from outside too, as a message posted; its words are taken as the
  // frame begins, so a frame is built for them while the window is away)
  // (asked every frame: it keeps what it saw for the next)
  int views_said = embed_mode ? mb_views_said_in(win_active) : mb_views_waiting();
  int outside = outside_asked || views_said;
  outside_asked = 0;
  outside_telling++;
  mb_images_tell(outside_cb);
  mb_marks_tell(outside_cb);
  mb_views_tell(outside_cb);
  device_tell(outside_cb);
  update_tell(outside_cb);
  mb_mic_tell(outside_cb);
  mb_midi_tell(outside_cb);
  outside_telling--;
  int away = pw <= 0 || ph <= 0 || win_slot_away(ws);
  // (one the host asks at once, mb_embed_present_now, drawn out of sight too, its root window minimized among it)
  if (ws->present_now && pw > 0 && ph > 0 && !iconic && !win_render_suspended()) away = 0;
  if (away) {
    if (window_hidden) update_commit_health_once();
    int embedded = embed_mode && ws->is_embedded_child;
    int first = ws->frame_w <= 0 || ws->frame_h <= 0;
    if (embedded) {
      outside = ws->outside_owed || views_said;
      ws->outside_owed = 0;
      ws->want_frame = 0;  // (what was told just now asked for: this one)
    }
    int build = outside || mb_post_pending() || (first && embedded);
    // (none built yet: at the size it has, an embedded surface of none at the one it was attached at; a window with
    // none, minimized from the start, has nothing to build at)
    if (build && first) {
      if (pw <= 0 || ph <= 0) pw = ws->attached_pw, ph = ws->attached_ph;
      build = pw > 0 && ph > 0;
    }
    if (build && embedded && !mb_away_frame_take(&ws->away_frames, mb_now_ms())) {
      ws->outside_owed = 1;
      build = 0;
    }
    if (!build) {
      ws->deferred_frame = 1;
      ws->last_begin = -1.0;
      receipt_probe_while_away(ws);
      return;
    }
    if (first) {
      if (!ws->is_embedded_texture) ws->scale = win_scale(ws->h);
      if (ws->scale <= 0.0) ws->scale = 1.0;
      ws->frame_w = pw / ws->scale;
      ws->frame_h = ph / ws->scale;
      // (painted, where its native views are is read from what it paints, and presented nowhere: its words at its own
      // scale; the frames after it paint nothing, and leave the text the windows shown have as it is)
      mb_text_window(&ws->refusals);
      mb_text_set_scale(ws->scale * ws->window_content_zoom);
    }
    frame_late = 0.0;
    ws->last_begin = -1.0;
    presenting = 0;
    flight_built++, flight_built_w[win_active]++;
    if (win_active == 0) first_frame_begun = 1;
    // (the window as the frame began: the app's frame may show it again, close it, or open another in its slot)
    int away_wid = win_active;
    uint64_t away_gen = ws->live_gen;
    frame_depth++;
    // (built out of sight, a frame as any: the wake its frame before asked let go of, asked again for what it waits on)
    mb_wake_slots_frame_begun(&wakes, win_active);
    mb_cb.frame(win_active, ws->frame_w, ws->frame_h, ws->scale, mb_now_ms());
    if (--frame_depth == 0 && presented_deferred) presented_post();
    if (first) mb_text_window(NULL);
    // (what a device's first draw makes and compiles made now, out of sight, not as the host shows it)
    if (first && embedded) mb_render_draw_ahead();
    presenting = 1;
    after_first_frame();
    // (only that same window, still open: away again as it is now, or brought back by the app in it, win_suspend.h)
    WinSlot *aw = &win_slots[away_wid];
    if (aw->live_gen == away_gen && win_slot_live(aw) && !aw->closing) {
      mb_win_after_away_frame(win_slot_away(aw), &aw->want_frame, &aw->paced_at, &aw->paced_margin,
                              &aw->deferred_frame);
      receipt_probe_while_away(aw);
      // (a frame takes so many of a page's words at most: the rest, the next's)
      if (embedded && mb_views_said_in(away_wid)) aw->want_frame = aw->outside_owed = 1;
    }
    frame_counted();
    return;
  }
  ws->outside_owed = 0;
  ws->away_frames.due = 0.0;
  // (as many of its frames in flight as it may have, win_flight.h: this one not built, the app's frame not run for a
  // frame that would not be drawn; asked again a beat on, what changed meanwhile drawn then)
  if (!ws->present_now && frame_waits_for_flight()) {
    flight_held++, flight_held_w[win_active]++;
    double at = mb_now_ms() + display_period();
    if (ws->paced_at < 0.0 || at < ws->paced_at) {
      ws->paced_at = at;
      ws->paced_margin = 0.0;
    }
    return;
  }
  if (!ws->is_embedded_texture) {
    double was = ws->scale;
    ws->scale = win_scale(ws->h);
    if (ws->scale != was) {
      ime_place();  // the candidate window is placed in pixels
      mb_views_rescale();
    }
  }
  if (ws->scale <= 0.0) ws->scale = 1.0;
  ws->frame_w = pw / ws->scale;
  ws->frame_h = ph / ws->scale;
  mb_text_window(&ws->refusals);
  mb_text_set_scale(ws->scale * ws->window_content_zoom);
  double t_set_begin = (sizing && win_active == sizing_win && ws->resized_in_loop) ? mb_now_ms() : 0.0;
  mb_render_set_top_offset(top_in);
  mb_render_set_size(pw, ph, ws->frame_w / ws->window_content_zoom, ws->frame_h / ws->window_content_zoom,
                     ws->scale * ws->window_content_zoom);
  ws->drawn_pw = pw;
  ws->drawn_ph = ph;
  ws->frame_buf_gen = ws->buf_gen;
  double begins = mb_now_ms();
  frame_late = ws->last_begin >= 0.0 && !script ? mb_frame_late_from_begin(ws->last_begin, begins, display_period(), 0) : 0.0;
  // (its frame asks again for each moment it still waits on: the wake its frame before asked let go of, its alone)
  mb_wake_slots_frame_begun(&wakes, win_active);
  double prev_building = building_for;
  building_for = begins;
  int orig_wid = win_active;
  uint64_t orig_gen = win_slots[orig_wid].live_gen;
  flight_built++, flight_built_w[win_active]++;
  if (win_active == 0) first_frame_begun = 1;
  if (mb_receipt_win_surface(ws->is_embedded_child, ws->is_embedded_texture)) mb_receipt_arm(&ws->receipt);
  frame_depth++;
  mb_cb.frame(win_active, ws->frame_w, ws->frame_h, ws->scale, begins);
  if (--frame_depth == 0 && presented_deferred) presented_post();
  // (its frame over: what begins a frame outside a window (offscreen, a film) keeps the text's own)
  mb_text_window(NULL);
  building_for = prev_building;
  after_first_frame();
  WinSlot *orig_ws = (orig_wid >= 0 && orig_wid < MB_WINS &&
                      win_slots[orig_wid].live_gen == orig_gen &&
                      (orig_wid == 0 || win_slot_live(&win_slots[orig_wid])))
                         ? &win_slots[orig_wid]
                         : NULL;
  if (orig_ws) {
    if (orig_ws->is_embedded_child) orig_ws->ready_for_sync_resize = 1;
    if (sizing && orig_wid == sizing_win && orig_ws->resized_in_loop) {
      double set_ms = begins - t_set_begin;
      double frame_ms = mb_now_ms() - begins;
      double pres_ms = mb_render_last_present_ms();
      if (set_ms > orig_ws->resize_max_set_ms) orig_ws->resize_max_set_ms = set_ms;
      if (frame_ms > orig_ws->resize_max_frame_ms) orig_ws->resize_max_frame_ms = frame_ms;
      if (pres_ms > orig_ws->resize_max_present_ms) orig_ws->resize_max_present_ms = pres_ms;
    }
    orig_ws->last_begin = mb_frame_late_next(orig_ws->want_frame, begins);
  }
  frame_counted();
  update_commit_health_once();
}

// (draw_frame_here, counted: the whole of it, what it tells outside before the app's frame among it, is never entered
// again by a WM_SIZE drawing at once, win_size_sync)
static int draw_depth;
static void draw_frame(void) {
  int telling = outside_telling;
  outside_telling = 0;
  draw_depth++;
  draw_frame_here();
  draw_depth--;
  outside_telling = telling;
}

// The window held out of sight as it opens (@hostapi.window_hold, said before mb_host_run): cloaked (DWM's: shown, its
// frames drawn and presented at its size and scale on its screen, none of it composed onto the screen) till the app
// shows it (mb_host_window_show), then uncloaked once the compositor has taken the frame it was shown in: it comes up
// with the app's page drawn, not with nothing for the page's first moments. So is each window beside the first, till
// its first frame is (win_open: held).
static int window_held, window_shown, window_to_show;
static int win0_held_show_cmd, win0_held_restore_max;
static int win0_reveal;

// Window `s` hidden by the app: the first hidden (or to the tray) or still held out of sight till the app shows it,
// one beside it hidden (window_set_visible false, op 9 to show it again).
static int win_slot_hidden(const WinSlot *s) {
  return s == &win_slots[0] ? (window_hidden || tray_hidden || (window_held && !window_shown)) : s->hidden_by_app;
}

#ifndef DWMWA_CLOAKED
#define DWMWA_CLOAKED 14
#endif
#ifndef DWM_CLOAKED_APP
#define DWM_CLOAKED_APP 0x00000001
#endif

// Window `s` cloaked by DWM: held till its frame, or as Invar last cloaked it (`cloaked`). One no longer held whose
// cloak the app may have taken off itself (keep_cloaked: by DWM directly) asked of DWM, its own cloak only (not the
// shell's, another virtual desktop's), so that it is never left passing the pointer through once it is seen.
static int win_slot_cloaked(WinSlot *s) {
  if (s->held) return 1;
  if (!s->cloaked || !s->h) return 0;
  DWORD how = 0;
  if (SUCCEEDED(DwmGetWindowAttribute(s->h, DWMWA_CLOAKED, &how, sizeof how)) && (how & DWM_CLOAKED_APP) == 0)
    s->cloaked = 0;
  return s->cloaked;
}

// Window `s` out of reach of the pointer whatever its click regions: said to ignore it, cloaked by DWM (held or kept
// cloaked, which leaves it visible to WindowFromPoint), closing or hidden (win_backdrop.h mb_win_effective_ignores).
static int win_slot_click_through(WinSlot *s) {
  return mb_win_effective_ignores(s->ignores_mouse, win_slot_cloaked(s), s->closing, win_slot_hidden(s), 0, 0, 0);
}

// Whether the window being drawn waits, before its frame is built, for the frames it has in flight on the device
// (mb_render_flight_full): not a window of a texture (none in flight of its own), nor one being sized (by the person,
// or an embedded child's synchronous resize: each of its sizes drawn as it goes), nor a frame that must be presented
// (a held window's, mb_win_must_present).
static int frame_waits_for_flight(void) {
  // (sized: by the person in the move or size loop, or an embedded child in its synchronous resize burst, each size
  // drawn as it comes: WM_SIZE's draw_frame, embed_resize_reconcile_at)
  int texture = ws->is_embedded_texture != 0;
  int sizing_it = (sizing && win_active == sizing_win) || ws->embed_resize_reconcile_at >= 0.0 ||
                  (size_sync_wid >= 0 && size_sync_wid == win_active);
  int must = mb_win_must_present(ws->held, win_active == 0, win0_reveal, window_to_show, window_shown);
  if (texture || sizing_it || must) return 0;
  return mb_win_flight_holds(mb_render_flight_full(win_active), 1, must, sizing_it, texture);
}

// INVAR_FLIGHT_TRACE=1: once a second, what the frames did (built, held to what is in flight, presented, Presents
// refused, fences let go of at their limit, in flight now), for a run on a real machine.
static void flight_trace_say(void) {
  static int on = -1;
  static double at;
  if (on < 0) {
    const char *e = invar_getenv("INVAR_FLIGHT_TRACE");
    on = e && *e && *e != '0';
    at = mb_now_ms();
  }
  if (!on) return;
  double now = mb_now_ms();
  if (now - at < 1000.0) return;
  at = now;
  int presented = 0, refused = 0, released = 0, in_flight = 0;
  mb_render_flight_counts(&presented, &refused, &released, &in_flight);
  double vblank;
  fprintf(stderr, "win: flight built=%d held=%d presented=%d refused=%d released=%d in_flight=%d beat_ms=%.2f\n", flight_built,
          flight_held, presented, refused, released, in_flight, mb_render_beat_ms(&vblank));
  // (and by window: which of them built, was held, presented, and how long its fences took to read)
  for (int k = 0; k < MB_WINS; k++) {
    if (!win_slot_live(&win_slots[k])) continue;
    int p = 0, r = 0, n = 0, reads = 0, held_ad = 0;
    double lo = 0.0, hi = 0.0;
    mb_render_flight_counts_win(k, &p, &r, &n, &reads, &lo, &hi, &held_ad);
    // (held: its frames not built, and its adaptive steps not taken, held to what is in flight)
    // (cloaked: 1 till its first frame is presented, 2 till the compositor has it; backed_off, paced: held back for)
    fprintf(stderr,
            "win: flight wid=%d built=%d held=%d presented=%d refused=%d in_flight=%d reads=%d read_ms=%.0f..%.0f "
            "cloaked=%d backed_off=%d paced=%d\n",
            k, flight_built_w[k], flight_held_w[k] + held_ad, p, r, n, reads, lo, hi, win_slots[k].held,
            win_slots[k].present_backoff_until > 0.0, mb_render_pace_holds(k));
    flight_built_w[k] = flight_held_w[k] = 0;
  }
  fflush(stderr);
  flight_built = flight_held = 0;
}
// window center, hide, and close-interception hooks
static int window_center_pending = 0;
typedef int32_t (*mb_window_close_fn)(int32_t wid);
static mb_window_close_fn window_close_cb = NULL;
typedef int32_t (*mb_before_quit_fn)(void);
static mb_before_quit_fn before_quit_cb = NULL;
static void tell_state(void);
static void bring_back(void);
static int win_take_foreground(HWND h);

static void win_front_top_level(HWND h) {
  if (!h) return;
  if (IsIconic(h)) ShowWindow(h, SW_RESTORE);
  int took = win_take_foreground(h);
  if (mb_win_front_needs_z_fallback(1, took)) {
    SetWindowPos(h, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  }
}

static int cloak(HWND h, BOOL on) {
  if (!SUCCEEDED(DwmSetWindowAttribute(h, DWMWA_CLOAK, &on, sizeof on))) return 0;
  // (what DWM took, kept by the window it is: the pointer passed through while cloaked, win_slot_click_through)
  for (int k = 0; k < MB_WINS; k++)
    if (h && win_slots[k].h == h) win_slots[k].cloaked = on ? 1 : 0;
  return 1;
}
static int cloak_v(void *h, int on) { return cloak((HWND)h, on ? TRUE : FALSE); }

// What each embedded surface asked of its root window's cloak, and every root Invar cloaked and has not seen
// uncloaked (embed_flags.h MbEmbedCloakBook, win.h mb_embed_set_root_cloaked): let go of as a surface is detached or
// closed (win_closed); an owed uncloak retried at every ask, detach and tick, and by a timer of the embed message
// window of its own, backing off, while any is owed (a host that drives no tick, its last surface closed), so that no
// root window is left cloaked by Invar.
#define EMBED_CLOAK_ROOTS 32
#define MB_CLOAK_RETRY_TIMER_ID 4
#define EMBED_CLOAK_RETRY_MIN_MS 250u
#define EMBED_CLOAK_RETRY_MAX_MS 8000u
static MbEmbedRootCloak embed_cloak_slots[MB_WINS];
static uintptr_t embed_cloak_roots[EMBED_CLOAK_ROOTS];
static MbEmbedCloakBook embed_cloak_book = {embed_cloak_slots, MB_WINS, embed_cloak_roots, EMBED_CLOAK_ROOTS};
static UINT embed_cloak_retry_ms;  // (the retry timer's period now: 0 none set)
// (embed_flags.h mb_embed_cloak_fn: a window gone is uncloaked, nothing left of it; never cloaked)
static int embed_cloak_call(uintptr_t root, int on, void *ctx) {
  (void)ctx;
  HWND h = (HWND)root;
  if (!IsWindow(h)) return on ? 0 : 1;
  return cloak(h, on ? TRUE : FALSE);
}
// The retry timer as what is owed has it: set (its period doubled each time it is set again, up to the most) while
// an uncloak is owed, killed once none is.
static void embed_cloak_timer(void) {
  if (!embed_msg_hwnd) return;
  if (!mb_embed_root_cloak_owed(&embed_cloak_book)) {
    if (embed_cloak_retry_ms) KillTimer(embed_msg_hwnd, MB_CLOAK_RETRY_TIMER_ID);
    embed_cloak_retry_ms = 0;
    return;
  }
  UINT ms = embed_cloak_retry_ms ? embed_cloak_retry_ms * 2u : EMBED_CLOAK_RETRY_MIN_MS;
  if (ms > EMBED_CLOAK_RETRY_MAX_MS) ms = EMBED_CLOAK_RETRY_MAX_MS;
  if (ms != embed_cloak_retry_ms && SetTimer(embed_msg_hwnd, MB_CLOAK_RETRY_TIMER_ID, ms, NULL)) embed_cloak_retry_ms = ms;
}
// What is owed tried again (a tick, the retry timer), the timer then as it has it.
static void embed_cloak_retry(void) {
  if (!mb_embed_root_cloak_owed(&embed_cloak_book)) {
    if (embed_cloak_retry_ms) embed_cloak_timer();
    return;
  }
  mb_embed_root_cloak_retry(&embed_cloak_book, embed_cloak_call, NULL);
  embed_cloak_timer();
}

// The windows whose swap chains a trim just took to 16x16, as the renderer says (`trimmed`, one bit a window; hidden
// or minimized alike): their buffers gone, win_reveal.h mb_win_buffer_lost.
static void win_note_trimmed(uint32_t trimmed) {
  for (int k = 0; k < MB_WINS; k++) {
    WinSlot *s = &win_slots[k];
    if (!s->h || !(trimmed & (1u << k))) continue;
    mb_win_buffer_lost(s->is_embedded_child || s->is_embedded_texture, &s->buf_gen, &s->trimmed, &s->held,
                       k == 0 ? &win0_reveal : NULL);
  }
}

// Before a hidden window is shown again (mb_host_window_set_visible, op 9, bring_back): cloaked and held till its
// first frame back is presented where its hide trimmed it, so DWM never composes the empty 16x16 buffer.
static void win_reshow_hold(WinSlot *s) {
  if (!s->h) return;
  if (!mb_win_reshow_hold(s->h, s->is_embedded_child || s->is_embedded_texture, s->closing,
                          IsWindowVisible(s->h) != 0, s->trimmed, &s->held, &s->present_retries, cloak_v))
    return;
  s->uncloak_retry_at = -1.0;
  if (s == &win_slots[0]) mb_win0_reveal_on_trim(&win0_reveal);
  // (cloaked again: clicks pass through it till it is uncloaked, held_shown_now)
  win_apply_ignores_mouse(s);
}

// After a window's hide: a hold still waiting for its frame let go of (and uncloaked unless the app keeps it so).
static void win_rehide_release(WinSlot *s) {
  mb_win_front_clear(&s->front_on_uncloak);
  if (!s->h || s->closing || !s->held) return;
  s->uncloak_retry_at = -1.0;
  mb_win_rehide_release(s->h, s->closing, s->keep_cloaked, &s->held, &s->present_retries, cloak_v);
}

void mb_app_reveal_after_frame(int wid) {
  if (wid == 0 && hwnd) {
    win0_reveal = 1;
    win_slots[0].want_frame = 1;
    InvalidateRect(hwnd, NULL, FALSE);
  }
}

void mb_app_cancel_reveal(int wid) {
  if (wid == 0) win0_reveal = 0;
}

void mb_app_window_keep_cloaked(int wid, int on) {
  if (wid < 0 || wid >= MB_WINS) return;
  win_slots[wid].keep_cloaked = on != 0;
  // (let go of: its cloak, should the app have taken it off itself, no longer passing the pointer through)
  if (!on && win_slots[wid].h) {
    win_hit_rects_refresh_slot(&win_slots[wid]);
    (void)win_sync_raw_mouse();
  }
}

// window center, hide, show-from-hidden, and close callback
static int win_fit_center(WinSlot *w, HMONITOR mon, double cw, double ch);
// (centred on the monitor it is on, its size held to that monitor's work area: win_role_size.h win_fit_center)
static void center_hwnd(HWND h) {
  if (!h) return;
  for (int k = 0; k < MB_WINS; k++)
    if (win_slots[k].h == h) {
      win_fit_center(&win_slots[k], NULL, 0, 0);
      return;
    }
}

// (hold/center/hide/show act solely on the primary window slot 0 / `hwnd`, never on a framework overlay slot `wid > 0`)
void mb_host_window_hold(void) { window_held = 1; }

void mb_host_window_center(void) {
  if (hwnd) center_hwnd(hwnd);
  else if (first_held()) mb_first_said_put(&first_said, MB_SAID_CENTER);
  else window_center_pending = 1;
}

void mb_host_window_hide(void) {
  window_hidden = 1;
  win0_held_restore_max = 0;
  mb_win_front_clear(&win_slots[0].front_on_uncloak);
  mb_non_mod_keys_clear(&win_slots[0].phys_non_mod_keys);
  if (hwnd) {
    // (hiding to the tray with no icon there to come back by: minimized instead, never out of reach)
    int how = hide_to_tray_enabled ? mb_tray_hide_on_hide(1, win_can_hide_to_tray(), IsWindowVisible(hwnd) != 0)
                                   : MB_TRAY_HIDE_PLAIN;
    if (how == MB_TRAY_HIDE_TO_TRAY) tray_hidden = 1;
    // (minimized, not hidden: on the taskbar, mb_host_window_show restores it as an iconic window)
    if (how == MB_TRAY_HIDE_MINIMIZE) window_hidden = 0;
    ShowWindow(hwnd, how == MB_TRAY_HIDE_MINIMIZE ? SW_MINIMIZE : SW_HIDE);
    win_rehide_release(&win_slots[0]);
    win_apply_ignores_mouse(&win_slots[0]);
    (void)win_sync_raw_mouse();
    tell_state();
  }
}

void mb_host_window_show(void) {
  if (window_held && !window_shown && !window_hidden) {
    window_to_show = 1;
    win_slots[0].present_retries = 0;
    win_slots[0].want_frame = 1;
    if (mb_win_held_should_front_on_show(win0_held_show_cmd, win_slots[0].no_activate)) {
      mb_win_front_defer_if_held(1, &win_slots[0].front_on_uncloak);
    }
    return;
  }
  int was_hidden = window_hidden;
  window_hidden = 0;
  if (hwnd && (was_hidden || !IsWindowVisible(hwnd) || IsIconic(hwnd))) {
    if (window_held && !window_shown) {
      window_to_show = 0;
      window_shown = 1;
      win0_held_restore_max = 0;
      cloak(hwnd, FALSE);
    }
    bring_back();
    (void)win_sync_raw_mouse();
  }
}

void mb_host_set_window_close(mb_window_close_fn f) { window_close_cb = f; }
void mb_host_set_before_quit(mb_before_quit_fn f) { before_quit_cb = f; }

static void win_occlusion_schedule_check(void);

// After a round of frames, the compositor's beat waited for (mb_render_pace: what they presented taken by it): a window
// held whose frame is there uncloaked, the first window once the app has shown it.
static void held_shown_now(void) {
  double now = mb_now_ms();
  for (int k = 1; k < MB_WINS; k++) {
    WinSlot *w = &win_slots[k];
    if (!w->h || w->held != 2 || w->closing) continue;
    if (w->hidden_by_app) ShowWindow(w->h, SW_HIDE);
    int was_through = win_slot_click_through(w);
    int uncloaked = mb_win_held_shown_step(w->h, &w->held, w->keep_cloaked, now, &w->uncloak_retry_at, &w->paced_at,
                                           &w->paced_margin, cloak_v);
    // (uncloaked, or let go of: its clicks taken again where it takes them)
    if (uncloaked || was_through != win_slot_click_through(w)) win_hit_rects_refresh_slot(w);
    if (uncloaked) win_occlusion_schedule_check();
    if (!w->is_overlay && mb_win_front_take_on_uncloak(uncloaked, w->closing, w->hidden_by_app, &w->front_on_uncloak)) {
      win_front_top_level(w->h);
      tell_state();
    }
  }
  // (the first: one decision, whatever holds it, win_reveal.h mb_win0_reveal_step)
  if (!hwnd) return;
  WinSlot *w0 = &win_slots[0];
  int w0_was_through = win_slot_click_through(w0);
  int first_ready = mb_win_try_reveal_win0(&window_to_show, &window_shown, 1, w0->submitted_this);
  int w0_uncloaked = mb_win0_reveal_step(hwnd, &w0->held, &win0_reveal, first_ready, window_to_show && !window_shown,
                                         w0->closing, w0->keep_cloaked, now, &w0->uncloak_retry_at, &w0->paced_at,
                                         &w0->paced_margin, cloak_v);
  mb_win0_clear_hold_on_uncloak(w0_uncloaked, window_held, &window_to_show, &window_shown);
  if (w0_uncloaked || w0_was_through != win_slot_click_through(w0)) win_hit_rects_refresh_slot(w0);
  if (w0_uncloaked) win_occlusion_schedule_check();
  if (w0_uncloaked && win0_held_restore_max) {
    win0_held_restore_max = 0;
    if (!w0->closing && !window_hidden && !tray_hidden) ShowWindow(hwnd, SW_SHOWMAXIMIZED);
  }
  if (mb_win_front_take_on_uncloak(w0_uncloaked, w0->closing, window_hidden || tray_hidden, &w0->front_on_uncloak)) {
    win_front_top_level(hwnd);
    tell_state();
  }
}

// What the frames presented since the last round owe the compositor waited for, and what was held shown then.
static void frames_paced_with(void (*pace_fn)(void)) {
  // (the first's reveal's frame finished for the compositor, not again at each round while its refused uncloak waits)
  if (win0_reveal == 2 && !mb_win_uncloak_waits(mb_now_ms(), &win_slots[0].uncloak_retry_at)) mb_render_finish();
  double t0 = mb_now_ms();
  pace_fn();
  double waited = mb_now_ms() - t0;
  // (the compositor's beat waited for longer than any frame should: said, with how long, as the present's is)
  if (waited >= MB_WIN_SLOW_SAY_MS) {
    fprintf(stderr, "win: pace slow ms=%.0f\n", waited);
    fflush(stderr);
  }
  held_shown_now();
}

static void frames_paced(void) { frames_paced_with(mb_render_pace); }

static void frames_paced_resize(void) { frames_paced_with(mb_render_pace_resize); }

// A held window whose present the renderer backed off (win_reveal.h mb_win_present_held_back): its frames kept back
// from the rounds while its deadline stands, so none is drawn for it only to wait for the compositor's beat; others go
// on. The deadline is the window's own state, never a clock read here.
static int win_slot_must_present(int k) {
  return mb_win_must_present(win_slots[k].held, k == 0, win0_reveal, window_to_show, window_shown);
}
static int win_slot_present_held_back(int k) {
  return mb_win_present_held_back(win_slot_must_present(k), win_slots[k].present_backoff_until);
}
// Whether window `k` sits the round out, for either: its present backed off, or its next frame not due yet on its own
// display (mb_render_pace_holds), which one that must present does not wait for.
static int win_slot_held_back(int k) {
  return win_slot_present_held_back(k) || (mb_render_pace_holds(k) && !win_slot_must_present(k));
}
// The loop's pass over the windows' backoff deadlines (win_reveal.h mb_win_backoff_tick) at its one reading of the
// clock: 1 where one still stands.
static int win_backoffs_tick(double now, int first) {
  int pending = 0;
  for (int k = first; k < MB_WINS; k++) {
    WinSlot *s = &win_slots[k];
    if (!win_slot_live(s) || s->closing) {
      s->present_backoff_until = 0.0;
      continue;
    }
    if (s->present_backoff_until <= 0.0) continue;
    if (mb_win_backoff_tick(now, win_slot_must_present(k), win_slot_away(s), &s->present_backoff_until,
                            &s->want_frame, &s->deferred_frame))
      pending = 1;
  }
  return pending;
}

static int any_want_frame(void) {
  for (int k = 0; k < MB_WINS; k++) {
    if (!win_slot_live(&win_slots[k]) || win_slots[k].closing) continue;
    if (mb_win_window_wants_round(
            win_slots[k].want_frame,
            mb_win_should_step_adaptive(mb_render_adaptive_settling(k), win_slot_away(&win_slots[k])),
            win_slot_held_back(k)))
      return 1;
  }
  return 0;
}

// The windows of the run that want a frame each drawn, put in place for it, then the compositor's beat waited for once
// (mb_render_pace): 1 when any was drawn. Begun with the one refused (win_reveal.h mb_win_round_first).
static int frames_round(void) {
  static int first;
  int any = 0, drew = 0;
  for (int k = 0; k < MB_WINS; k++) {
    win_slots[k].presented_this = 0;
    win_slots[k].submitted_this = 0;
  }
  for (int i = 0; i < MB_WINS; i++) {
    int k = (first + i) % MB_WINS;
    if (!win_slot_live(&win_slots[k]) || win_slots[k].closing) continue;
    // (held back: neither drawn nor stepped, its wanted frame kept for when that ends)
    if (win_slot_held_back(k)) continue;
    if (win_slots[k].want_frame) {
      any = 1;
      drew = k;
      int back = win_active;
      win_use(k);
      draw_frame();
      win_put_back(back);
    } else {
      win_slots[k].last_begin = -1.0;
      int settling = mb_render_adaptive_settling(k);
      if (settling) {
        if (win_slot_away(&win_slots[k])) {
          win_slots[k].deferred_frame = 1;
        } else {
          uint64_t orig_gen = win_slots[k].live_gen;
          int step_res = mb_win_step_in_place(k, win_active, win_use, win_put_back, mb_render_adaptive_step);
          int same_slot = (win_slots[k].live_gen == orig_gen && win_slot_live(&win_slots[k]));
          if (step_res > 0) {
            any = 1;
            drew = k;
            if (same_slot) {
              win_slots[k].submitted_this = 1;
              if (mb_render_last_presented(k)) win_slots[k].presented_this = 1;
            }
          } else if (step_res < 0 && same_slot) {
            any = 1;
            drew = k;
            win_slots[k].want_frame = 1;
            int back = win_active;
            win_use(k);
            draw_frame();
            win_put_back(back);
          }
        }
      }
    }
  }
  int any_presented = 0, owed[MB_WINS];
  for (int k = 0; k < MB_WINS; k++) {
    WinSlot *s = &win_slots[k];
    if (s->presented_this) any_presented = 1;
    owed[k] = win_slot_live(s) && !s->closing && !win_slot_away(s) && mb_render_present_owed(k);
  }
  first = mb_win_round_first(owed, MB_WINS, first);
  if (mb_win_should_pace_skipped(any, any_presented, any_want_frame())) {
    // (owed by a window that drew: one held back, or on a slower display, does not hold up the rest)
    int back = win_active;
    win_use(drew);
    mb_render_pace_skipped();
    win_put_back(back);
  }
  if (any) {
    // In embedded host mode, never block the host's UI thread in DwmFlush/Sleep;
    // flush held-shown state immediately and let the host message loop pace frames.
    if (embed_mode) held_shown_now();
    else frames_paced();
  }
  return any;
}

// ---- input method ----

static void ime_compose(const WCHAR *s, int n, int cursor);

// The system's input method given the window while a field takes the keys, but one of digits (a code, an amount) or a
// secret (a password; @hostapi.ime_action_number, ime_action_decimal, ime_action_secret): an input method there catches the digits and letters
// typed (a Chinese one, on by default, turned 1 into a candidate), and a secret's words would go through it. Without
// one the keys still come as WM_CHAR, as a keyboard's own. Taken away, what it was composing is let go.
static void ime_sync(void) {
  if (!ws->h) return;
  int want = ws->ime_active && (ws->key_catching || (ws->ime_action != 3 && ws->ime_action != 7 && ws->ime_action != 4));
  if (want == ws->ime_associated) return;
  if (want) {
    ImmAssociateContextEx(ws->h, NULL, IACE_DEFAULT);
  } else {
    if (mb_win_ime_can_cancel_composition(ws->h, GetFocus())) {
      HIMC imc = ImmGetContext(ws->h);
      if (imc) {
        ImmNotifyIME(imc, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
        ImmReleaseContext(ws->h, imc);
      }
    }
    ImmAssociateContextEx(ws->h, NULL, 0);
    // (a field still taking the keys is told its composition went)
    if (ws->ime_active && ws->marked_len) ime_compose(NULL, 0, 0);
    ws->marked_len = 0;
  }
  ws->ime_associated = want;
}

// the kind of field taking the keys (@hostapi.ime_action_*), said just before set_ime (editor.pion)
void mb_host_ime_action(int32_t kind) {
  ws->ime_action = kind;
  ime_sync();
}

// What the input method was composing let go by the field itself (@hostapi.ime_let_go: its words sent or set): the
// system's composition cancelled, so that it does not go on in words that are gone.
void mb_host_ime_let_go(void) {
  // Dictation can retain a revision buffer even after committing the preedit.
  ws->marked_len = 0;
  if (!mb_win_ime_can_cancel_composition(ws->h, GetFocus())) return;
  HIMC imc = ImmGetContext(ws->h);
  if (!imc) return;
  ImmNotifyIME(imc, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
  ImmReleaseContext(ws->h, imc);
}

void mb_host_ime_field_session(int32_t session) {
  if (mb_win_ime_change_session(&ws->ime_field_session, session)) {
    ws->ime_focus_recovery_pending = session > 0;
    mb_host_ime_let_go();
  }
}

static void ime_place(void) {
  if (!mb_win_ime_can_place(ws->ime_active, ws->h, GetFocus())) return;
  int x = (int)lround(ws->caret[0] * ws->scale), y = (int)lround(ws->caret[1] * ws->scale) + ws->top_inset_px;
  int b = (int)lround((ws->caret[1] + ws->caret[3]) * ws->scale) + ws->top_inset_px;
  // The system caret as tall as the caret's line is now (CreateCaret takes the place of the one the thread has): it
  // was only ever as tall as the line of the field that first took the input method, and an input method that places
  // its candidates by the caret's rectangle before the composition's first update (Microsoft Pinyin) put them over
  // the words of a field with a taller line.
  int ch = mb_win_ime_caret_px(y, b);
  if (ch != ws->caret_px && CreateCaret(ws->h, NULL, 1, ch)) ws->caret_px = ch;
  SetCaretPos(x, y);  // some input methods follow the system caret
  HIMC imc = ImmGetContext(ws->h);
  if (!imc) return;
  COMPOSITIONFORM cf = {CFS_POINT, {x, y}, {0, 0, 0, 0}};
  ImmSetCompositionWindow(imc, &cf);
  CANDIDATEFORM cand = {0, CFS_EXCLUDE, {x, b}, {x, y, x + 1, b}};
  ImmSetCandidateWindow(imc, &cand);
  ImmReleaseContext(ws->h, imc);
}

// Where the caret's line is on the screen and how tall it is, as an input method asks (WM_IME_REQUEST's
// IMR_QUERYCHARPOSITION: Microsoft's input methods place their candidates by this where it is answered, through
// TSF's bridge to IMM32): the rectangle ime_place gives the system caret and the forms, in screen pixels. Answered
// only for the character the caret is known to stand at (mb_win_ime_answers_char_pos: the first, before anything
// is composed); any other is left unanswered, and the input method goes by what ime_place set.
static int ime_char_position(HWND h, IMECHARPOSITION *cp) {
  if (!cp || cp->dwSize < sizeof(IMECHARPOSITION)) return 0;
  if (!mb_win_ime_answers_char_pos(ws->ime_active, ws->h, GetFocus(), cp->dwCharPos, ws->marked_len)) return 0;
  POINT p = {(LONG)lround(ws->caret[0] * ws->scale), (LONG)lround(ws->caret[1] * ws->scale) + ws->top_inset_px};
  int b = (int)lround((ws->caret[1] + ws->caret[3]) * ws->scale) + ws->top_inset_px;
  RECT doc;
  if (!GetClientRect(h, &doc)) return 0;
  doc.top += ws->top_inset_px;
  cp->cLineHeight = (UINT)mb_win_ime_caret_px((int)p.y, b);
  ClientToScreen(h, &p);
  MapWindowPoints(h, NULL, (POINT *)&doc, 2);
  cp->pt = p;
  cp->rcDocument = doc;
  return 1;
}

static void ime_compose(const WCHAR *s, int n, int cursor) {
  ws->marked_len = n;
  if (n == 0) send_text(1, L"", 0, 0, 0);
  else send_text(1, s, n, cursor, 0);
}

static void ime_commit(const WCHAR *s, int n) {
  ws->marked_len = 0;
  send_text(0, s, n, 0, 0);
}

static WCHAR *ime_string(HIMC imc, DWORD which, int *n) {
  LONG bytes = ImmGetCompositionStringW(imc, which, NULL, 0);
  if (bytes <= 0) {
    *n = 0;
    return NULL;
  }
  WCHAR *s = (WCHAR *)malloc((size_t)bytes);
  ImmGetCompositionStringW(imc, which, s, (DWORD)bytes);
  *n = (int)(bytes / sizeof(WCHAR));
  return s;
}

static void ime_composition(LPARAM lp) {
  HIMC imc = ImmGetContext(ws->h);
  if (!imc) return;
  int n;
  if (lp & GCS_RESULTSTR) {
    WCHAR *s = ime_string(imc, GCS_RESULTSTR, &n);
    ime_commit(s, n);
    free(s);
  }
  if (lp & GCS_COMPSTR) {
    WCHAR *s = ime_string(imc, GCS_COMPSTR, &n);
    int cursor = (lp & GCS_CURSORPOS) ? (int)ImmGetCompositionStringW(imc, GCS_CURSORPOS, NULL, 0) : n;
    ime_compose(s, n, cursor < 0 || cursor > n ? n : cursor);
    free(s);
  } else if (!(lp & GCS_RESULTSTR) && ws->marked_len) {
    ime_compose(NULL, 0, 0);  // composition cancelled
  }
  ImmReleaseContext(ws->h, imc);
  ime_place();
}

// ---- clipboard ----

// The clipboard's words pasted (text kind 8: put in as typed, a step of its own to undo).
static void paste(void) {
  if (!OpenClipboard(hwnd)) return;
  HANDLE h = GetClipboardData(CF_UNICODETEXT);
  const WCHAR *p = h ? (const WCHAR *)GlobalLock(h) : NULL;
  if (p) {
    size_t n = wcslen(p), k = 0;
    WCHAR *s = (WCHAR *)malloc((n + 1) * sizeof(WCHAR));
    for (size_t i = 0; i < n; i++)
      if (!(p[i] == '\r' && p[i + 1] == '\n')) s[k++] = p[i];
    GlobalUnlock(h);
    CloseClipboard();
    if (k) send_text(8, s, (int)k, 0, 0);
    free(s);
    return;
  }
  CloseClipboard();
}

// ---- keys ----

// files from outside: the system's dialog, let go on the window
#include "win_files.h"
static int file_drag_ole_ready;
// the device beyond the window (device.pion): a key catcher's keys, the clipboard, awake
// (a key catcher's windows: each of the run's, its own field and composition: win_keys.h)
static int keys_typing(HWND h) {
  int k = win_of(h);
  return k >= 0 && win_slots[k].ime_active && !win_slots[k].marked_len;
}
static int keys_catching(HWND h) {
  int k = win_of(h);
  return k >= 0 && win_slots[k].key_catching;
}
static void keys_set_catching(int on) {
  ws->key_catching = (on & ~MB_KEY_CATCH_PHYSICAL) != 0;
  ws->phys.on = (on & MB_KEY_CATCH_PHYSICAL) != 0;
  // (the app let go of what its catcher held as the keyboard left it)
  if (!ws->phys.on) win_phys_clear(&ws->phys, ws->h);
}
static int keys_physical(HWND h) {
  int k = win_of(h);
  return k >= 0 && win_slots[k].phys.on;
}
#define KEYS_OURS(h) (win_of(h) >= 0)
#define KEYS_TYPING(h) keys_typing(h)
#define KEYS_CATCHING(h) keys_catching(h)
#define KEYS_SET_CATCHING(on) keys_set_catching(on)
#define KEYS_PHYSICAL(h) keys_physical(h)
// (its frame the window in place's, as a test of it has its one)
#define want_frame ws->want_frame
#include "win_device.h"
#undef want_frame
// its log files: what it says on stderr, its performance record
#include "win_logs.h"
// the app's life: once for its person, put away to the notification area, links, in front or not, light or dark
static void win_sync_resign_levels_live(void);
static void win_sync_resign_levels_inactive(void);
static void win_sync_resign_levels(int active);
static void win_sync_fg_event_hook(void);
static void win_unhook_fg_event_hook(void);
static void win_sync_occ_event_hook(void);
static void win_occlusion_follow(void);
static void embed_sync_host_window_hooks(void);
static void embed_unhook_host_windows(void);
static void embed_owed_told(int k);
static void win_occlusion_refresh_all(void);
static void win_occlusion_clear_immediate(WinSlot *w);
static void secret_off(int quitting);

// ---- the foreground taken for what the user asked for (a hotkey, the tray icon: win_intent_at, win_fg_take.h) ----

// mb_now_ms as the user last asked for a window of ours in a way that may not count as our input (win_fg_take.h), -1
// once used. Noted by: a global hotkey of either kind (hotkey_fired: WM_HOTKEY, the double-tap hook's WM_MB_DT_FIRE),
// a click or Space / Enter on the notification area icon (tray_said: NIN_SELECT, NIN_KEYSELECT), and a toast
// notification tapped (WM_MB_TAPPED, where CreateToastNotifierWithId + add_Activated + PostMessageW may not carry a
// foreground grant). Not by the app started again (life_handed, which the second instance hands the right with
// AllowSetForegroundWindow): another entry the user asks a window by is added here.
static double win_intent_at = -1.0;
static volatile LONG win_nudge_busy;  // a SendInput of win_nudge not returned yet

// INVAR_FG_TRACE=1: one stderr line per try (booleans only), for a probe on a real machine
static int win_fg_trace(void) {
  static int t = -1;
  if (t < 0) {
    const char *e = invar_getenv("INVAR_FG_TRACE");
    t = e && *e && *e != '0';
  }
  return t;
}

static DWORD WINAPI win_nudge_proc(LPVOID arg) {
  (void)arg;
  INPUT in;
  memset(&in, 0, sizeof in);
  in.type = INPUT_MOUSE;  // (no move, no button: the cursor stays, no app sees a key)
  SendInput(1, &in, sizeof in);
  InterlockedExchange(&win_nudge_busy, 0);
  return 0;
}

// One empty input sent, this process the last to receive input: waited for no longer than MB_WIN_FG_NUDGE_WAIT_MS.
// 1 sent (its thread done), 0 started but not done in time (the hotkey's chance spent all the same, no second try on
// it), -1 not started.
static int win_nudge(void) {
  if (InterlockedCompareExchange(&win_nudge_busy, 1, 0) != 0) return -1;
  HANDLE t = CreateThread(NULL, 0, win_nudge_proc, NULL, 0, NULL);
  if (!t) {
    InterlockedExchange(&win_nudge_busy, 0);
    return -1;
  }
  int done = WaitForSingleObject(t, MB_WIN_FG_NUDGE_WAIT_MS) == WAIT_OBJECT_0;
  CloseHandle(t);
  return done ? 1 : 0;
}

// The keys' focus of the thread in front (GetGUIThreadInfo: a web view's child of another process seen too): in `h`
// (itself or a child of it) 1, none at all -1, elsewhere 0.
static int win_focus_in(HWND h) {
  GUITHREADINFO gi;
  memset(&gi, 0, sizeof gi);
  gi.cbSize = sizeof gi;
  if (!GetGUIThreadInfo(0, &gi) || !gi.hwndFocus) return -1;
  return gi.hwndFocus == h || IsChild(h, gi.hwndFocus);
}

// Top-level window `h` of this thread made the foreground window with the keys: 1 where it is (read back), 0 where
// the system refused. Past the foreground lock only right after the user asked (win_intent_at, win_fg_take.h).
static int win_take_foreground(HWND h) {
  if (!h) return 0;
  int plain = -1, nudged = -1;
  int recent = mb_win_fg_intent_recent(mb_now_ms(), win_intent_at);
  if (GetForegroundWindow() != h) {
    SetForegroundWindow(h);
    plain = GetForegroundWindow() == h;
    if (mb_win_fg_should_nudge(plain, recent, win_nudge_busy != 0)) {
      nudged = win_nudge();
      if (nudged == 1) SetForegroundWindow(h);
    }
  }
  int fg = GetForegroundWindow() == h;
  // (in front with no focus anywhere: the window itself takes the keys; a focus already in it, a web view's, kept)
  if (fg && win_focus_in(h) < 0) SetFocus(h);
  int focus = win_focus_in(h) == 1;
  int took = mb_win_fg_took(fg, focus);
  win_intent_at = mb_win_fg_intent_after(win_intent_at, nudged >= 0, took);
  if (win_fg_trace()) {
    fprintf(stderr, "invar-fg intent=%d plain=%c nudge=%c fg=%d focus=%d\n", recent,
            plain < 0 ? '-' : '0' + plain, nudged < 0 ? '-' : '0' + nudged, fg, focus);
    fflush(stderr);
  }
  return took;
}

static void roles_on_quit(void);
#define MB_WIN_OCCLUSION_WIN32
#include "win_occlusion.h"
#include "win_occlusion_watch.h"
#include "win_life.h"
static int post_same(UINT msg) {
  return msg == WM_APP || msg == WM_MB_POSTED || msg == WM_MB_STATE || msg == WM_MB_NETWORK || msg == WM_MB_PICKED ||
         msg == WM_MB_QUIT;
}
static int post_kept(UINT msg) { return msg == WM_MB_CALL; }
// the app keeping itself current: a newer build's installer downloaded, checked, run
#include "win_update.h"
// the system's idle seconds (hostapi::system_idle_seconds)
#include "win_idle.h"
// the first closed by its person and put away (hostapi::window_state_id's | 4)
#include "win_put_away.h"
#include "win_window_act.h"

static void win_held_record(uint16_t vk, int32_t code) {
  if (!vk || !code) return;
  for (int i = 0; i < ws->held_key_count; i++) {
    if (ws->held_keys[i].vk == vk) {
      ws->held_keys[i].code = code;
      return;
    }
  }
  if (ws->held_key_count < 32) {
    ws->held_keys[ws->held_key_count].vk = vk;
    ws->held_keys[ws->held_key_count].code = code;
    ws->held_key_count++;
  }
}

static int32_t win_held_take(uint16_t vk) {
  for (int i = 0; i < ws->held_key_count; i++) {
    if (ws->held_keys[i].vk == vk) {
      int32_t code = ws->held_keys[i].code;
      ws->held_keys[i] = ws->held_keys[--ws->held_key_count];
      return code;
    }
  }
  return 0;
}

void mb_host_window_key_record(int32_t wid, uint16_t vk, int32_t code) {
  if (wid < 0 || wid >= MB_WINS || (wid > 0 && !win_slot_live(&win_slots[wid]))) return;
  if (!vk || !code) return;
  int back = win_active;
  win_use(wid);
  win_held_record(vk, code);
  win_put_back(back);
}

int32_t mb_host_window_key_up(int32_t wid, uint16_t vk, int32_t mods) {
  if (wid < 0 || wid >= MB_WINS || (wid > 0 && !win_slot_live(&win_slots[wid]))) return 0;
  int back = win_active;
  win_use(wid);
  if (!vk) {
    int32_t codes[32];
    int n = ws->held_key_count;
    for (int i = 0; i < n; i++) codes[i] = ws->held_keys[i].code;
    ws->held_key_count = 0;
    if (outside_cb) {
      for (int i = 0; i < n; i++) {
        if (codes[i]) outside_cb(MB_OUTSIDE_KEY_UP, codes[i], mods);
      }
    }
    win_put_back(back);
    return 0;
  }
  int32_t code = win_held_take(vk);
  if (code && outside_cb) outside_cb(MB_OUTSIDE_KEY_UP, code, mods);
  win_put_back(back);
  return code != 0;
}

static uint32_t win_non_mod_key_down_seq;

static int win_key_event_is_modifier(HWND h, WPARAM wp, LPARAM lp) {
  uint16_t vk = (uint16_t)wp;
  uint16_t resolved = 0;
  if (vk == VK_PROCESSKEY) {
    UINT r = h ? ImmGetVirtualKey(h) : 0;
    if (!r || r == VK_PROCESSKEY) {
      UINT sc = (UINT)((lp >> 16) & 0xFF);
      if (sc) r = MapVirtualKeyW(((lp & (1L << 24)) ? 0xE000u : 0u) | sc, MAPVK_VSC_TO_VK_EX);
    }
    resolved = (uint16_t)r;
  }
  return mb_win_event_is_modifier(vk, (uint32_t)lp, resolved);
}

static int32_t win_held_take_code(int32_t code) {
  if (!code) return 0;
  for (int i = 0; i < ws->held_key_count; i++) {
    if (ws->held_keys[i].code == code) {
      ws->held_keys[i] = ws->held_keys[--ws->held_key_count];
      return code;
    }
  }
  return 0;
}

static int win_held_drain(WinSlot *w, int32_t codes[32]) {
  int n = w->held_key_count;
  for (int i = 0; i < n; i++) codes[i] = w->held_keys[i].code;
  w->held_key_count = 0;
  mb_non_mod_keys_clear(&w->phys_non_mod_keys);
  return n;
}

static void win_held_release_all(void) {
  win_phys_all_up(&ws->phys, win_active, ws->h);
  int32_t codes[32];
  int n = win_held_drain(ws, codes);
  if (outside_cb) {
    for (int i = 0; i < n; i++) {
      if (codes[i]) outside_cb(MB_OUTSIDE_KEY_UP, codes[i], 0);
    }
  }
}

static void win_emit_key(int32_t code, int32_t mods) {
  if (ws->cur_down_active && code != 0) win_held_record(ws->cur_down_vk, code);
  if (ws->cur_down_active && ws->cur_down_repeat) mods |= MB_KEY_REPEAT;
  // (INVAR_FG_TRACE: the key handed to the app, as which window's; named only from a short list of keys that type
  // nothing, win_key_trace.h: what the person types stays out of the log)
  if (win_fg_trace()) {
    if (mb_win_trace_code_named(code)) fprintf(stderr, "invar-fg key_to_app wid=%d code=%d\n", win_active, (int)code);
    else fprintf(stderr, "invar-fg key_to_app wid=%d code=char\n", win_active);
    fflush(stderr);
  }
  mb_cb.key(win_active, code, mods);
}

// A paste by key (`mods` the app's Ctrl with what else is held): files on it (Explorer's copied ones) or a picture (PNG,
// or a bitmap): the app's Ctrl+V (1000 + v), which reads the clipboard for them (@hostapi.clip_read), as a page's paste
// takes them as files; so is HTML with Ctrl alone in a document that takes it (hostapi ime_action_rich); else its words
static void paste_key(int mods) {
  if (mb_win_paste_reads_html(mods, ws->ime_active, ws->ime_action,
                              IsClipboardFormatAvailable(RegisterClipboardFormatW(L"HTML Format"))) ||
      IsClipboardFormatAvailable(CF_HDROP) ||
      IsClipboardFormatAvailable(RegisterClipboardFormatW(L"PNG")) || IsClipboardFormatAvailable(CF_DIB) ||
      IsClipboardFormatAvailable(CF_DIBV5) || IsClipboardFormatAvailable(CF_BITMAP)) {
    win_emit_key(1000 + 'v', mods);
  } else {
    paste();
  }
}

// A key meets the host as the app's last frame left it (a Mac's frameBeforeKey, mac_app.m). What a window was handed
// from outside its own frames and events (an embedder giving a surface what it shows: a field given the focus) the
// host learns with that window's next frame (ime_active: ui's sync_ime), so a key that came before it was sent on as
// the app's own key and its WM_CHAR dropped (key_down, char_in). The app says when that is so (ime_owed), and only
// then is the frame owed drawn before the key, as an embedded child's resize draws its own (WM_SIZE); a frame owed
// for anything else is the next beat's as ever.
static void frame_before_key(void) {
  if (!ws->ime_owed || !ws->want_frame || !render_ready || building_for >= 0.0 || win_slot_away(ws)) return;
  if (embed_mode && !mb_win_embed_tick_enter(&embed_sched)) return;
  ws->last_begin = -1.0;
  draw_frame();
  if (embed_mode) {
    mb_win_embed_tick_leave(&embed_sched);
    embed_sync_timer(0);
  }
}

static void key_down(WPARAM vk, int is_repeat) {
  uint16_t prev_vk = ws->cur_down_vk;
  int prev_active = ws->cur_down_active;
  int prev_repeat = ws->cur_down_repeat;
  ws->cur_down_vk = (uint16_t)vk;
  ws->cur_down_active = 1;
  ws->cur_down_repeat = is_repeat != 0;
  // a key catcher's focus (win_device.h): its keys (a composition under way keeps them)
  if (ws->key_catching && ws->ime_active && ws->marked_len == 0) {
    int cmods = 0;
    int caught = catch_vk_code(vk, &cmods);
    if (caught) {
      win_held_record((uint16_t)vk, caught);
      if (is_repeat) cmods |= MB_KEY_REPEAT;
      mb_cb.key(win_active, caught, cmods);
      ws->cur_down_vk = prev_vk;
      ws->cur_down_active = prev_active;
      ws->cur_down_repeat = prev_repeat;
      return;
    }
  }
  int mods = mods_now();
  UINT base = MapVirtualKeyW((UINT)vk, MAPVK_VK_TO_CHAR) & 0x7FFF;
  if (base >= 'A' && base <= 'Z') base += 'a' - 'A';
  // Shift+Insert: the system's other key for a paste, what a clipboard manager may press for one (Raycast does): as
  // Ctrl+V
  if (vk == VK_INSERT && mods == 1) {
    paste_key(2);
    ws->cur_down_vk = prev_vk;
    ws->cur_down_active = prev_active;
    ws->cur_down_repeat = prev_repeat;
    return;
  }
  // a shortcut of Ctrl's, or a character typed with AltGr (win_altgr.h): with a field its WM_CHAR comes by itself
  uint32_t typed = mb_win_altgr_char((UINT)vk, mods);
  MbWinKeySay say = mb_win_key_say((uint32_t)vk, mods, typed, base, ws->ime_active);
  if (say.paste || say.code || typed) {
    if (say.paste) paste_key(say.mods);
    else if (say.code) win_emit_key(say.code, say.mods);
    ws->cur_down_vk = prev_vk;
    ws->cur_down_active = prev_active;
    ws->cur_down_repeat = prev_repeat;
    return;
  }
  int code = mb_win_key_named((uint32_t)vk);
  // (Insert is a key catcher's alone; the menu key an input method's while it composes; Page Up and Page Down scroll the
  // list under the pointer, without a field to type in)
  if (vk == VK_INSERT || (vk == VK_APPS && ws->marked_len != 0) ||
      ((vk == VK_PRIOR || vk == VK_NEXT) && ws->ime_active))
    code = 0;
  if (code) {
    win_emit_key(code, mods);
    ws->cur_down_vk = prev_vk;
    ws->cur_down_active = prev_active;
    ws->cur_down_repeat = prev_repeat;
    return;
  }
  // a character with no field to take it (Space, a letter): the app's, as 1000 + it
  if (!ws->ime_active && base >= 32) win_emit_key(1000 + (int)base, mods);
  ws->cur_down_vk = prev_vk;
  ws->cur_down_active = prev_active;
  ws->cur_down_repeat = prev_repeat;
}

// Whether the root top-level window of `h` (handling both top-level HWNDs and embedded WS_CHILD HWNDs) has a native
// Win32 HMENU attached.
static int win_root_has_menu(HWND h) {
  HWND root = GetAncestor(h, GA_ROOT);
  return (root && GetMenu(root) != NULL) ? 1 : 0;
}

// Return whether the window procedure should consume the message.
static void win_phys_key_message(HWND h, WPARAM wp, LPARAM lp, int down) {
  win_phys_message(&ws->phys, win_active, h, wp, lp, down, ws->phys.on && ws->ime_active, mods_told(), ws->marked_len > 0);
}
static int win_dispatch_vk_down(HWND h, WPARAM wp, LPARAM lp, int is_sys) {
  if (!is_sys) {
    // (INVAR_FG_TRACE: a key at this window's procedure, its virtual key only where it is on a short list of keys
    // that type nothing, win_key_trace.h; any other only as a key that came, no scan code ever: what the person
    // types, an input method's keys too, stays out of the log)
    if (win_fg_trace()) {
      if (mb_win_trace_vk_named((unsigned)wp)) fprintf(stderr, "invar-fg keydown wid=%d vk=%u\n", win_active, (unsigned)wp);
      else fprintf(stderr, "invar-fg keydown wid=%d vk=char\n", win_active);
      fflush(stderr);
    }
    frame_before_key();
  }
  win_phys_key_message(h, wp, lp, 1);
  int is_mod = win_key_event_is_modifier(h, wp, lp);
  if (!is_mod) {
    mb_non_mod_keys_down(&ws->phys_non_mod_keys, mb_win_phys_key((uint16_t)wp, (uint32_t)lp));
    (void)mb_non_mod_seq_bump(&win_non_mod_key_down_seq);
  }
  int is_repeat = (lp & (1L << 30)) != 0;
  if (!is_sys && outside_cb && wp == VK_SPACE && !is_repeat && !ws->ime_active)
    outside_cb(MB_OUTSIDE_SPACE, 0, 1);
  if (wp == VK_SHIFT || wp == VK_CONTROL || wp == VK_MENU) mb_cb.key(win_active, 0, mods_told());
  if (!is_sys) {
    if (embed_mode && embed_unhandled_key_handler_cb) {
      int unhandled_res = mb_win_embed_try_unhandled_key(
          embed_mode, embed_unhandled_key_handler_cb, embed_unhandled_key_handler_ctx,
          win_active, is_mod, ws->ime_active, (uint32_t)wp, mods_now());
      if (unhandled_res >= 0) return unhandled_res;
    }
    key_down(wp, is_repeat);
    return 1;
  }
  // Alt with a key: a key catcher's shortcut (win_device.h)
  if (ws->key_catching && ws->ime_active && ws->marked_len == 0) {
    int cmods = 0;
    int caught = catch_vk_code(wp, &cmods);
    if (caught) {
      win_held_record((uint16_t)wp, caught);
      if (is_repeat) cmods |= MB_KEY_REPEAT;
      mb_cb.key(win_active, caught, cmods);
      return 1;
    }
  }
  if (wp == VK_LEFT && go_back()) return 1;
  // Alt+Right: forward, the app's key (key_forward)
  if (wp == VK_RIGHT) {
    win_held_record((uint16_t)wp, 40);
    mb_cb.key(win_active, 40, is_repeat ? MB_KEY_REPEAT : 0);
    return 1;
  }
  // Shift+F10 arrives as WM_SYSKEYDOWN on Win32; dispatch canonical key_code_f10 (51) and suppress system menu bar.
  if (wp == VK_F10 && mods_now() == 1 && ws->marked_len == 0) {
    win_held_record((uint16_t)wp, 51);
    mb_cb.key(win_active, 51, 1 | (is_repeat ? MB_KEY_REPEAT : 0));
    return 1;
  }
  // Single Alt+<key> / Alt+Shift+<key> (non-reserved, and only when the root window has no native HMENU):
  // dispatch to the app so shortcuts and hotkey recorders work without intercepting host menu mnemonics.
  {
    int mods = mods_now();
    UINT ch = MapVirtualKeyW((UINT)wp, MAPVK_VK_TO_CHAR);
    int32_t alt_code = mb_win_syskey_alt_code((uint32_t)wp, mods, (uint32_t)ch, ws->marked_len, win_root_has_menu(h));
    if (alt_code) {
      win_held_record((uint16_t)wp, alt_code);
      mb_cb.key(win_active, alt_code, mods | (is_repeat ? MB_KEY_REPEAT : 0));
      return 1;
    }
  }
  return 0;
}

static int win_dispatch_vk_up(WPARAM wp, LPARAM lp, int is_sys) {
  win_phys_key_message(ws->h, wp, lp, 0);
  mb_non_mod_keys_up(&ws->phys_non_mod_keys, mb_win_phys_key((uint16_t)wp, (uint32_t)lp));
  if (outside_cb && wp == VK_SPACE) outside_cb(MB_OUTSIDE_SPACE, 0, 0);
  if (wp == VK_SHIFT || wp == VK_CONTROL || wp == VK_MENU) {
    mb_cb.key(win_active, 0, mods_told());
    return !is_sys;
  }
  int mods = 0;
  if (mb_win_key_types((uint32_t)wp, &mods)) mods &= ~(2 | 4);
  int32_t code = win_held_take((uint16_t)wp);
  if (code && outside_cb) {
    outside_cb(MB_OUTSIDE_KEY_UP, code, mods);
  }
  for (int k = 0; k < MB_WINS; k++) {
    if (k == win_active || (k > 0 && !win_slot_live(&win_slots[k]))) continue;
    int back = win_active;
    win_use(k);
    int32_t other = win_held_take((uint16_t)wp);
    if (other && outside_cb) outside_cb(MB_OUTSIDE_KEY_UP, other, mods);
    win_put_back(back);
  }
  return 0;
}

static void char_in(WCHAR c) {
  if (IS_HIGH_SURROGATE(c)) {
    ws->high_surrogate = c;
    return;
  }
  if (IS_LOW_SURROGATE(c)) {
    WCHAR pair[2] = {ws->high_surrogate, c};
    if (ws->high_surrogate) send_text(0, pair, 2, 0, 0);
    ws->high_surrogate = 0;
    return;
  }
  ws->high_surrogate = 0;
  // control characters arrive as keys (Enter, Backspace) or shortcuts; with no field, characters are keys (key_down)
  if (c < 0x20 || c == 0x7F || !ws->ime_active) return;
  send_text(0, &c, 1, 0, 0);
}

// ---- the window ----

// What the pointer's event being handled came from (@hostapi.event_finger): 1 a finger, 0 a mouse or a pen (or a
// finger the system made a mouse of: over a web view), -1 none being handled
static int event_by = -1;
int32_t mb_host_event_finger(void) { return event_by; }
int32_t mb_host_event_stylus(double *out, int32_t len) {
  (void)out;
  (void)len;
  return 0;
}

static void pointer_by(int by, int kind, double x, double y, int button) {
  event_by = by;
  mb_cb.pointer(win_active, kind, x, y, button);
  event_by = -1;
}

static void pointer(int kind, LPARAM lp) {
  win_sync_scale_for_input(ws->h);
  pointer_by(0, kind, GET_X_LPARAM(lp) / ws->scale, (GET_Y_LPARAM(lp) - ws->top_inset_px) / ws->scale, 0);
}

static void pointer_button(int kind, LPARAM lp, int button) {
  win_sync_scale_for_input(ws->h);
  pointer_by(0, kind, GET_X_LPARAM(lp) / ws->scale, (GET_Y_LPARAM(lp) - ws->top_inset_px) / ws->scale, button);
}

// The pointer held by a window (@hostapi.set_pointer_lock): the system's pointer hidden and held where it is (clipped to
// that one pixel), the mouse read raw (WM_INPUT's RAWMOUSE, its own distance each time in the mouse's own counts, as a
// browser's movementX on Windows and as the other machine's SendInput moves by them, summed till the app takes it:
// mb_host_pointer_delta) and each read a move where the pointer stays; let
// go of as the window goes out of focus (WM_KILLFOCUS, WM_ACTIVATE) or is closed.
static int lock_win = -1;
static POINT lock_at;
static double lock_dx, lock_dy;
static HWND raw_mouse_target = NULL;
static DWORD raw_mouse_flags = RIDEV_REMOVE;
static int raw_mouse_hit_active = 0;

static int win_sync_raw_mouse(void) {
  HWND hit_target = NULL;
  for (int i = 0; i < MB_WINS; i++) {
    WinSlot *s = &win_slots[i];
    if (!s->h || s->closing || !win_hit_region(s) || s->ignores_mouse) continue;
    if ((GetWindowLongW(s->h, GWL_STYLE) & WS_CHILD) != 0) continue;
    if (i == 0 ? window_hidden : s->hidden_by_app) continue;
    hit_target = s->h;
    break;
  }
  raw_mouse_hit_active = hit_target != NULL ? 1 : 0;

  HWND want_target = NULL;
  DWORD want_flags = RIDEV_REMOVE;
  int lock_on = (lock_win >= 0 && lock_win < MB_WINS && win_slots[lock_win].h != NULL);
  if (lock_on) {
    want_target = win_slots[lock_win].h;
    want_flags = hit_target ? RIDEV_INPUTSINK : 0;
  } else if (hit_target) {
    want_target = (hwnd && (GetWindowLongW(hwnd, GWL_STYLE) & WS_CHILD) == 0) ? hwnd : hit_target;
    want_flags = RIDEV_INPUTSINK;
  }

  if (want_target == raw_mouse_target && want_flags == raw_mouse_flags) return 1;
  RAWINPUTDEVICE rid = {0x01, 0x02, want_flags, want_target};
  if (!RegisterRawInputDevices(&rid, 1, sizeof rid)) return 0;
  raw_mouse_target = want_target;
  raw_mouse_flags = want_flags;
  return 1;
}

static void lock_set(int on) {
  if (on == (lock_win >= 0)) return;
  if (on) {
    if (!ws->h || GetForegroundWindow() != ws->h) return;
    lock_win = win_active;
    if (!win_sync_raw_mouse()) {
      lock_win = -1;
      return;
    }
    GetCursorPos(&lock_at);
    RECT r = {lock_at.x, lock_at.y, lock_at.x + 1, lock_at.y + 1};
    ClipCursor(&r);
    ShowCursor(FALSE);
  } else {
    lock_win = -1;
    (void)win_sync_raw_mouse();
    ClipCursor(NULL);
    ShowCursor(TRUE);
  }
  lock_dx = lock_dy = 0;
}
void mb_host_pointer_lock(int32_t on) { lock_set(on ? 1 : 0); }
int32_t mb_host_pointer_locked(void) { return lock_win >= 0; }
void mb_host_pointer_delta(double *out) {
  out[0] = lock_dx;
  out[1] = lock_dy;
  lock_dx = lock_dy = 0;
}
// A raw read of the mouse while the pointer is held: its distance summed, a move told where the pointer stays.
static void lock_input(HWND h, LPARAM lp) {
  if (lock_win != win_active) return;
  RAWINPUT in;
  UINT size = sizeof in;
  if (GetRawInputData((HRAWINPUT)lp, RID_INPUT, &in, &size, sizeof(RAWINPUTHEADER)) == (UINT)-1) return;
  if (in.header.dwType != RIM_TYPEMOUSE || (in.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) return;
  if (in.data.mouse.lLastX == 0 && in.data.mouse.lLastY == 0) return;
  lock_dx += in.data.mouse.lLastX;
  lock_dy += in.data.mouse.lLastY;
  POINT p = lock_at;
  ScreenToClient(h, &p);
  pointer_by(0, 1, p.x / ws->scale, (p.y - ws->top_inset_px) / ws->scale, 0);
}

// The game controllers connected (@hostapi.gamepads): XInput's four slots, read as the W3C's Standard Gamepad (its
// sticks down positive: XInput's up), from whichever of its DLLs the system has (none: no controllers).
typedef struct {
  WORD wButtons;
  BYTE bLeftTrigger, bRightTrigger;
  SHORT sThumbLX, sThumbLY, sThumbRX, sThumbRY;
} XPad;
typedef struct {
  DWORD dwPacketNumber;
  XPad Gamepad;
} XState;
typedef DWORD(WINAPI *XGetState)(DWORD, XState *);
static XGetState xinput_get(void) {
  static int tried;
  static XGetState get;
  if (!tried) {
    tried = 1;
    HMODULE m = LoadLibraryW(L"xinput1_4.dll");
    if (!m) m = LoadLibraryW(L"xinput9_1_0.dll");
    if (m) get = (XGetState)(void *)GetProcAddress(m, "XInputGetState");
  }
  return get;
}
static double stick(SHORT v) { return v < 0 ? v / 32768.0 : v / 32767.0; }
int32_t mb_host_gamepads(double *out) {
  XGetState get = xinput_get();
  if (!get) return 0;
  int n = 0;
  for (DWORD i = 0; i < 4; i++) {
    XState st;
    if (get(i, &st) != ERROR_SUCCESS) continue;
    XPad *g = &st.Gamepad;
    WORD w = g->wButtons;
    // XInput's bits: 0x1 up, 0x2 down, 0x4 left, 0x8 right, 0x10 start, 0x20 back, 0x40 L3, 0x80 R3, 0x100 LB,
    // 0x200 RB, 0x1000 A, 0x2000 B, 0x4000 X, 0x8000 Y
    int b = ((w & 0x1000) ? 1 << 0 : 0) | ((w & 0x2000) ? 1 << 1 : 0) | ((w & 0x4000) ? 1 << 2 : 0) |
            ((w & 0x8000) ? 1 << 3 : 0) | ((w & 0x100) ? 1 << 4 : 0) | ((w & 0x200) ? 1 << 5 : 0) |
            (g->bLeftTrigger > 30 ? 1 << 6 : 0) | (g->bRightTrigger > 30 ? 1 << 7 : 0) | ((w & 0x20) ? 1 << 8 : 0) |
            ((w & 0x10) ? 1 << 9 : 0) | ((w & 0x40) ? 1 << 10 : 0) | ((w & 0x80) ? 1 << 11 : 0) |
            ((w & 0x1) ? 1 << 12 : 0) | ((w & 0x2) ? 1 << 13 : 0) | ((w & 0x4) ? 1 << 14 : 0) | ((w & 0x8) ? 1 << 15 : 0);
    double *o = out + n * 9;
    o[0] = i;
    o[1] = 1;
    o[2] = b;
    o[3] = stick(g->sThumbLX);
    o[4] = -stick(g->sThumbLY);
    o[5] = stick(g->sThumbRX);
    o[6] = -stick(g->sThumbRY);
    o[7] = g->bLeftTrigger / 255.0;
    o[8] = g->bRightTrigger / 255.0;
    n++;
  }
  return n;
}

// A touch screen's fingers (WM_POINTER*), each by its pointer id, handed on as they come (pointer kinds 10 down, 11
// moved, 12 up, 13 called off: cancelled, the capture taken; the id where a button goes), what they come to the app's
// to work out (touches.pion: two of them its, the first let go the second the first, one called off all of it); not a
// mouse the system makes of them (its press and hold a right click, its drag a selection). A finger that goes down on
// a web view with none down is left to the system, its mouse the page's (mb_views_input).
// (the fingers down that a window takes, the first of them, where it is and whether it moves the window: WinSlot's)
static int touch_at(UINT32 id) {
  for (int i = 0; i < 10; i++)
    if (ws->touch_taken[i] == id) return i;
  return -1;
}
// Whether window `s` may take keyboard focus (not a non-activating embedded surface, embed_flags.h).
static int win_may_focus(const WinSlot *s) { return mb_embed_should_focus(s->is_embedded_child, s->embed_flags); }
// Whether a pointer press on window `s` gives it the focus (SetFocus): not a non-activating embedded surface
// nor a standalone panel opted out via "activateOnPress": false (embed_flags.h).
static int win_may_focus_on_press(const WinSlot *s) {
  return mb_win_should_focus_on_press(s->is_embedded_child, s->embed_flags, s->panel, s->no_activate_on_press);
}
// The canvas of the window in place pressed at (x, y): the keys its own again, from a page or one about to take them.
static void win_canvas_pressed(HWND h, double x, double y) {
  if (!win_may_focus_on_press(ws)) return;
  SetFocus(h);
  mb_views_canvas_pressed(x, y);
}
static void win_canvas_pressed_at(HWND h, LPARAM lp) {
  win_canvas_pressed(h, GET_X_LPARAM(lp) / ws->scale, (GET_Y_LPARAM(lp) - ws->top_inset_px) / ws->scale);
}

// 1: taken (the system makes no mouse of it)
static int touch(HWND h, UINT msg, WPARAM wp) {
  UINT32 id = GET_POINTERID_WPARAM(wp);
  POINTER_INPUT_TYPE type;
  POINTER_INFO info;
  if (!id || !GetPointerType(id, &type) || type != PT_TOUCH || !GetPointerInfo(id, &info)) return 0;
  POINT p = info.ptPixelLocation;
  if (id == ws->touch_first || (msg == WM_POINTERDOWN && !ws->touch_first)) ws->touch_screen = p;
  // (the window moved by the finger: its moves the window's, its lift calls the press off for the app)
  if (ws->touch_moving && id == ws->touch_first && msg == WM_POINTERUPDATE) {
    HWND target = embed_mode ? GetAncestor(h, GA_ROOT) : h;
    if (!target) target = h;
    SetWindowPos(target, NULL, ws->touch_move_rect.left + p.x - ws->touch_move_from.x,
                 ws->touch_move_rect.top + p.y - ws->touch_move_from.y, 0, 0,
                 SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    return 1;
  }
  win_sync_scale_for_input(h);
  ScreenToClient(h, &p);
  double x = p.x / ws->scale, y = (p.y - ws->top_inset_px) / ws->scale;
  int at = touch_at(id), kind;
  if (msg == WM_POINTERDOWN) {
    if (at < 0) {
      int none = 1;
      for (int i = 0; i < 10; i++)
        if (ws->touch_taken[i]) none = 0;
      if (none && mb_views_pass_through(x, y)) return 0;
      int free = touch_at(0);
      if (free < 0) return 0;
      ws->touch_taken[free] = id;
    }
    if (!ws->touch_first) {
      ws->touch_first = id;
      win_canvas_pressed(h, x, y);
    }
    kind = 10;
  } else {
    if (at < 0) return 0;
    if (msg == WM_POINTERUPDATE) {
      kind = 11;
    } else {  // WM_POINTERUP, WM_POINTERCAPTURECHANGED
      ws->touch_taken[at] = 0;
      int moved = ws->touch_moving && id == ws->touch_first;
      if (id == ws->touch_first) ws->touch_first = 0, ws->touch_moving = 0;
      // (let go: up; cancelled, the capture taken from it, or it moved the window (the press the app's no more):
      // called off)
      kind = msg == WM_POINTERUP && !IS_POINTER_CANCELED_WPARAM(wp) && !moved ? 12 : 13;
    }
  }
  // a move's samples merged since the last (the oldest first, each at its own place and time: a fling's speed is
  // theirs), then the move itself at its own time, as Android's host hands a MotionEvent's history
  if (kind == 11) {
    UINT32 n = info.historyCount;
    if (n > 1) {
      POINTER_INFO past[64];
      if (n > 64) n = 64;
      if (GetPointerInfoHistory(id, &n, past)) {
        for (UINT32 i = n; i-- > 1;) {
          POINT q = past[i].ptPixelLocation;
          ScreenToClient(h, &q);
          event_t = past[i].PerformanceCount ? qpc_ms((LONGLONG)past[i].PerformanceCount) : -1;
          pointer_by(1, kind, q.x / ws->scale, (q.y - ws->top_inset_px) / ws->scale, (int)id);
        }
      }
    }
  }
  event_t = info.PerformanceCount ? qpc_ms((LONGLONG)info.PerformanceCount) : -1;
  pointer_by(1, kind, x, y, (int)id);
  event_t = -1;
  return 1;
}

static LPCSTR cursor_name(int kind) {
  switch (kind) {
    case 1: return IDC_HAND;
    case 2: return IDC_IBEAM;
    case 3: return IDC_SIZEWE;
    case 4: return IDC_SIZENS;
    case 5: return IDC_SIZEALL;
    case 6: return IDC_SIZEALL;
    case 7: return IDC_CROSS;
    case 8: return IDC_NO;
    case 9: return IDC_SIZENWSE;
    case 10: return IDC_SIZENESW;
    default: return IDC_ARROW;
  }
}

static void wheel(WPARAM wp, LPARAM lp, int horizontal) {
  win_sync_scale_for_input(ws->h);
  POINT p = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
  ScreenToClient(ws->h, &p);
  UINT lines = 3;
  SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &lines, 0);
  if (lines == WHEEL_PAGESCROLL) lines = 20;
  // a notch is WHEEL_DELTA; a line 100/3 points, as a browser scrolls (100 a notch of three lines), eased in by the
  // app (phase 4)
  double d = GET_WHEEL_DELTA_WPARAM(wp) / (double)WHEEL_DELTA * lines * (100.0 / 3.0);
  // what is held with it, above the phase (ui's wheel_mod_*), as the message says it (MK_*): a precision touchpad's
  // pinch comes as the wheel with MK_CONTROL and no Ctrl key down, so the keyboard's state would never see it
  WORD keys = GET_KEYSTATE_WPARAM(wp);
  int mods = ((keys & MK_SHIFT) ? 1 : 0) | ((keys & MK_CONTROL) ? 2 : 0) | (GetKeyState(VK_MENU) < 0 ? 4 : 0);
  // Shift turns a mouse's wheel sideways, as Explorer and the browsers do (Linux's host the same)
  if (!horizontal && (mods & 1)) horizontal = 1, d = -d;
  if (horizontal) mb_cb.wheel(win_active, p.x / ws->scale, (p.y - ws->top_inset_px) / ws->scale, d, 0, 4 | (mods << 4));
  else mb_cb.wheel(win_active, p.x / ws->scale, (p.y - ws->top_inset_px) / ws->scale, 0, -d, 4 | (mods << 4));
}

static void win_closed(int wid);
#define MB_SECRET_OFF_TIMER_ID 901
static int secret_off_pending;

static void embed_tick_internal(int from_host);

// A message of window `h`'s, handled with that window in place (win_use), the one in place before put back after.
static LRESULT wndproc_here(HWND h, UINT msg, WPARAM wp, LPARAM lp);
static LRESULT CALLBACK wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  if (embed_mode && embed_sys_hwnd && h == embed_sys_hwnd) {
    if (msg == WM_POWERBROADCAST) {
      if (wp == PBT_POWERSETTINGCHANGE && lp) {
        const POWERBROADCAST_SETTING *ps = (const POWERBROADCAST_SETTING *)lp;
        if ((IsEqualGUID(&ps->PowerSetting, &mb_guid_session_display_status) ||
             IsEqualGUID(&ps->PowerSetting, &mb_guid_console_display_state)) &&
            ps->DataLength >= sizeof(DWORD)) {
          DWORD st = 1;
          memcpy(&st, ps->Data, sizeof(DWORD));
          win_on_suspend_edge(mb_win_suspend_on_display_state(&win_suspend, (unsigned long)st));
        }
      } else {
        win_on_suspend_edge(mb_win_suspend_on_power_event(&win_suspend, (unsigned long)wp));
      }
      mb_win_panel_backdrop_invalidate_support();
      for (int k = 0; k < MB_WINS; ++k)
        if (win_slots[k].backdrop_want || win_slots[k].backdrop || win_slots[k].backdrop_rect_on ||
            win_slots[k].corner_radius > 0.0)
          win_panel_changed(k);
      return 0;
    }
    if (msg == WM_WTSSESSION_CHANGE) {
      win_on_suspend_edge(mb_win_suspend_on_wts_change(&win_suspend, (unsigned long)wp));
      if (wp == WTS_CONSOLE_CONNECT || wp == WTS_REMOTE_CONNECT || wp == WTS_SESSION_UNLOCK)
        mb_render_chains_retry_now();
      mb_win_panel_backdrop_invalidate_support();
      for (int k = 0; k < MB_WINS; ++k)
        if (win_slots[k].backdrop_want || win_slots[k].backdrop || win_slots[k].backdrop_rect_on ||
            win_slots[k].corner_radius > 0.0)
          win_panel_changed(k);
      return 0;
    }
    if (msg == WM_SETTINGCHANGE || msg == WM_DISPLAYCHANGE || msg == WM_DWMCOMPOSITIONCHANGED) {
      mb_win_panel_backdrop_invalidate_support();
      for (int k = 0; k < MB_WINS; ++k)
        if (win_slots[k].backdrop_want || win_slots[k].backdrop || win_slots[k].backdrop_rect_on ||
            win_slots[k].corner_radius > 0.0)
          win_panel_changed(k);
      return 0;
    }
    if (msg == WM_DESTROY) {
      if (embed_sys_power_notify) {
        UnregisterPowerSettingNotification(embed_sys_power_notify);
        embed_sys_power_notify = NULL;
      }
      if (embed_sys_wts_registered && wts_mod) {
        mb_wts_unreg_fn unreg = (mb_wts_unreg_fn)GetProcAddress(wts_mod, "WTSUnRegisterSessionNotification");
        if (unreg) unreg(h);
        embed_sys_wts_registered = 0;
      }
      embed_sys_hwnd = NULL;
      return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
  }
  if (embed_mode && h == embed_msg_hwnd) {
    switch (msg) {
      case WM_APP:
        if (wp == 2) {
          // Dedicated off-thread texture-slot release wake: drain queued releases
          // without broadcasting want_frame to unrelated windows. If any release
          // unblocked a backpressured surface, tick directly on the UI thread so
          // a second PostMessage failure can never strand the final frame.
          InterlockedExchange(&embed_rel_wake_posted, 0);
          if (embed_drain_deferred_releases()) {
            embed_tick_internal(0);
          }
          return 0;
        }
        if (wp != 0) {
          // Worker / outside wake (`mb_host_wake_now`): set outside_asked so
          // even hidden embedded surfaces drain queued worker results, and
          // schedule active surfaces to render.
          InterlockedExchange(&embed_outside_wake_posted, 0);
          outside_asked = 1;
          for (int k = 1; k < MB_WINS; k++) {
            if (win_slot_live(&win_slots[k])) win_slots[k].want_frame = win_slots[k].outside_owed = 1;
          }
        } else {
          mb_win_embed_on_wm_app_zero(&embed_sched);
        }
        embed_tick_internal(0);
        return 0;
      case WM_TIMER:
        if (wp == MB_EMBED_TIMER_ID) {
          mb_win_embed_on_timer_fired(&embed_sched);
          embed_tick_internal(0);
          return 0;
        }
        if (wp == MB_PRESENTED_TIMER_ID) {
          KillTimer(h, MB_PRESENTED_TIMER_ID);
          presented_tell();
          return 0;
        }
        if (wp == MB_PREPARE_TIMER_ID) {
          prepare_look();
          return 0;
        }
        if (wp == MB_CLOAK_RETRY_TIMER_ID) {
          embed_cloak_retry();
          return 0;
        }
        break;
      case WM_MB_POSTED:
        told_between(MB_OUTSIDE_POSTED, 0);
        embed_tick_internal(0);
        return 0;
      case WM_MB_STREAMED:
        told_between(MB_OUTSIDE_STREAMED, (int)wp);
        embed_tick_internal(0);
        return 0;
      case WM_MB_PICKED:
        picks_between();
        embed_tick_internal(0);
        return 0;
      case WM_MB_TOLD:
        told_between((int)wp, (int)lp);
        embed_tick_internal(0);
        return 0;
      case WM_MB_CALL:
        ((void (*)(void *))wp)((void *)lp);
        embed_tick_internal(0);
        return 0;
      case WM_MB_PRESENTED:
        presented_tell();
        return 0;
      case WM_MB_PREPARE:
        prepare_look();
        return 0;
      case WM_MB_STATE:
        tell_state();
        return 0;
      case WM_DESTROY:
        KillTimer(h, MB_EMBED_TIMER_ID);
        KillTimer(h, MB_PRESENTED_TIMER_ID);
        KillTimer(h, MB_CLOAK_RETRY_TIMER_ID);
        embed_cloak_retry_ms = 0;
        prepare_drop_all();
        presented_posted = 0;
        presented_deferred = 0;
        presented_retry_at = 0.0;
        mb_win_embed_on_timer_killed(&embed_sched);
        mb_win_embed_sched_reset(&embed_sched);
        embed_unhook_host_windows();
        InterlockedExchange(&embed_outside_wake_posted, 0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
  }
  int k = win_of(h);
  if (k < 0 && win_making >= 0 && !win_slots[win_making].h) win_slots[k = win_making].h = h;
  if (k < 0) return DefWindowProcW(h, msg, wp, lp);
  // (a window being closed: what comes to it till it is destroyed (keys, the pointer, the wheel, touch, the input
  // method, focus and activation) handed to the app no more, its tree let go of; only what is the window's own undone)
  if (k > 0 && win_slots[k].closing && mb_win_closing_drops(msg)) {
    if (GetCapture() == h) ReleaseCapture();
    if (msg == WM_KILLFOCUS) DestroyCaret();
    return DefWindowProcW(h, msg, wp, lp);
  }
  int back = win_active;
  win_use(k);
  LRESULT r = wndproc_here(h, msg, wp, lp);
  win_put_back(back);
  if (embed_mode) embed_owed_told(k);
  return r;
}

// live DPI conversion for snap maximize button rect
static int snap_rect_px(HWND h, RECT *out) {
  if (ws->snap_pt[2] <= 0 || ws->snap_pt[3] <= 0) return 0;
  double s = h ? win_scale(h) : ws->scale;
  if (s <= 0) s = 1.0;
  out->left = (LONG)lround(ws->snap_pt[0] * s);
  out->top = (LONG)lround(ws->snap_pt[1] * s) + ws->top_inset_px;
  out->right = (LONG)lround((ws->snap_pt[0] + ws->snap_pt[2]) * s);
  out->bottom = (LONG)lround((ws->snap_pt[1] + ws->snap_pt[3]) * s) + ws->top_inset_px;
  return out->right > out->left && out->bottom > out->top;
}

static int win_logical_rbutton_down(void) {
  int vk = GetSystemMetrics(SM_SWAPBUTTON) ? VK_LBUTTON : VK_RBUTTON;
  return (GetAsyncKeyState(vk) & 0x8000) != 0;
}

static void win_reconcile_right_down(int rbutton_logical_down) {
  if (mb_win_route_reconcile_right_down(&ws->right_down, rbutton_logical_down)) {
    pointer_by(0, 3, -1, -1, 2);
  }
}

static void win_canvas_sync_after_up(HWND h, WPARAM wp, LPARAM lp) {
  if (!ws->canvas_hovered || ws->mouse_captured_mask || ws->right_down) return;
  win_sync_scale_for_input(h);
  RECT cr;
  POINT pt = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
  int in_client = GetClientRect(h, &cr) && pt.y >= ws->top_inset_px && PtInRect(&cr, pt);
  int pass_through = (in_client && ws->scale > 0.0) ? mb_views_pass_through(pt.x / ws->scale, (pt.y - ws->top_inset_px) / ws->scale) : 0;
  if (mb_win_route_on_canvas_up_leave(&ws->canvas_hovered, ws->mouse_captured_mask, ws->right_down, in_client,
                                      pass_through)) {
    pointer_by(0, 7, -1, -1, 0);
    if (in_client && pass_through) {
      mb_views_input(WM_MOUSEMOVE, wp, lp);
    }
  }
}

// Minimized, maximized or restored as the title bar's buttons do it (win_window_act.h): the system command posted, so
// DefWindowProc carries it out with the system's own transition (and the first window's minimizing to the notification
// area, win_life.h life_message, sees it as it sees the taskbar's); ShowWindow where there is no such button.
static void win_act(HWND h, WPARAM sc) {
  if (!h || !sc) return;
  if (mb_win_act_by_syscommand(sc, GetWindowLongPtrW(h, GWL_STYLE)) && PostMessageW(h, WM_SYSCOMMAND, sc, 0)) return;
  ShowWindow(h, mb_win_act_show_cmd(sc));
}

// A top-level window's discrete change of size (maximized, restored, snapped, sized by the app): its frame at the new
// size drawn and presented in its WM_SIZE (exact size, not the live resize's buckets), before DWM's transition takes
// the window's content, as the move and size loop's WM_SIZE does for each size it goes through.
static void win_size_sync(HWND h, WPARAM wp, LPARAM lp, int occ_hidden) {
  if (win_active < 0 || h != ws->h) return;
  MbWinSizeSync s = {0};
  s.size_kind = (int)wp;
  s.pw = (int)LOWORD(lp);
  int top_in = win_refresh_top_inset(ws);
  s.ph = (int)HIWORD(lp) > top_in ? (int)HIWORD(lp) - top_in : 0;
  s.drawn_pw = ws->drawn_pw;
  s.drawn_ph = ws->drawn_ph;
  s.trimmed = ws->trimmed;
  s.embedded = ws->is_embedded_child || ws->is_embedded_texture || (GetWindowLongPtrW(h, GWL_STYLE) & WS_CHILD) != 0;
  s.sizing = sizing != 0;
  s.visible = IsWindowVisible(h) != 0;
  s.suspended = win_render_suspended();
  s.occluded = occ_hidden;
  s.render_ready = render_ready;
  s.reentered = draw_depth > 0 || frame_depth > 0 || size_sync_wid >= 0 || embed_sched.in_tick;
  // (held out of sight till a frame of it is presented, as it opens, is shown again or is revealed: that frame the
  // frames' round's, which uncloaks it, never one drawn here)
  s.held = ws->held != 0 || (win_active == 0 && ((window_held && !window_shown) || win0_reveal != 0));
  s.closing = ws->closing;
  if (!mb_win_size_sync_draws(&s)) return;
  int wid = win_active;
  size_sync_wid = wid;
  reset_all_last_begin();
  draw_frame();
  size_sync_wid = -1;
  if (win_active == wid && ws->h == h && mb_render_last_presented(wid)) ValidateRect(h, NULL);
}

static LRESULT wndproc_here(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  // Fail-open recovery if Windows dropped or reordered a resume/unlock/display-on notification.
  if (mb_win_suspend_active(&win_suspend)) {
    if (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN || msg == WM_POINTERDOWN ||
        msg == WM_KEYDOWN || msg == WM_CHAR || msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL) {
      win_clear_stale_suspend_on_input();
    } else if (msg == WM_SETFOCUS || (msg == WM_ACTIVATE && LOWORD(wp) != WA_INACTIVE)) {
      win_clear_stale_suspend_on_activate();
    }
  }
  // Zero-latency fail-open recovery from full-occlusion throttling on direct user input or activation.
  if (msg == WM_MOUSEACTIVATE || msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN ||
      msg == WM_POINTERDOWN || msg == WM_KEYDOWN || msg == WM_CHAR || msg == WM_MOUSEWHEEL ||
      msg == WM_MOUSEHWHEEL || msg == WM_SETFOCUS || (msg == WM_ACTIVATE && LOWORD(wp) != WA_INACTIVE)) {
    if (ws->occluded) win_occlusion_clear_immediate(ws);
  } else if (msg == WM_ACTIVATE && LOWORD(wp) == WA_INACTIVE) {
    win_occlusion_schedule_check();
    mb_views_window_left(win_active);
  }
  // the app's maximize button pressed (snap_held): the mouse the host's till it is let go, there or elsewhere
  if (ws->snap_held && (msg == WM_MOUSEMOVE || msg == WM_LBUTTONUP)) {
    POINT p = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
    RECT sr;
    int on = snap_rect_px(h, &sr) && PtInRect(&sr, p);
    if (msg == WM_LBUTTONUP) {
      ws->snap_held = 0;
      ReleaseCapture();
      snap_set(on ? 1 : 0);
      if (on) win_act(h, mb_win_act_syscommand(2, IsZoomed(h) != 0));
    } else {
      snap_set(on ? 2 : 0);
    }
    return 0;
  }
  // Sync child/window DPI scale before routing mouse events to either WebView2 or canvas.
  if (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) {
    win_sync_scale_for_input(h);
  }
  // Reconcile right_down if WM_RBUTTONUP was lost outside the window (WM_RBUTTONDOWN does not SetCapture).
  if (ws->right_down && msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST && msg != WM_RBUTTONUP) {
    win_reconcile_right_down((GET_KEYSTATE_WPARAM(wp) & MK_RBUTTON) != 0);
  } else if (ws->right_down && msg == WM_MOUSELEAVE) {
    win_reconcile_right_down(win_logical_rbutton_down());
  }
  // a button on the surface, before it goes to a web view or the canvas: a press makes its up its own again; the up of
  // a press click-through cancelled (the canvas's or a web view's, mb_embed_set_flags) swallowed, handed to neither
  if ((msg >= WM_LBUTTONDOWN && msg <= WM_MBUTTONDBLCLK) || (msg >= WM_XBUTTONDOWN && msg <= WM_XBUTTONDBLCLK)) {
    int bit = mb_views_button_of(msg, wp);
    if (msg == WM_LBUTTONUP || msg == WM_RBUTTONUP || msg == WM_MBUTTONUP || msg == WM_XBUTTONUP) {
      // (its capture let go as the press was cancelled: a capture held now is a newer press's, a web view's or the
      // canvas's, and kept)
      if (mb_embed_suppress_on_up(&ws->embed_up_suppress, bit)) return 0;
    } else {
      mb_embed_suppress_on_down(&ws->embed_up_suppress, bit);
    }
  }
  // the mouse over a web view (win_views.cpp) is its page's, except while the canvas owns an active drag
  // (a click-through embedded surface's: none, the pointer the windows' under it; a press held from before only)
  if (mb_win_route_should_try_views(ws->mouse_captured_mask, ws->right_down) &&
      !mb_embed_is_click_through(ws->is_embedded_child, ws->embed_flags) &&
      ((msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) || msg == WM_MOUSELEAVE) && mb_views_input(msg, wp, lp)) {
    int is_move = (msg == WM_MOUSEMOVE);
    int is_down = (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN || msg == WM_XBUTTONDOWN);
    int buttons_held = (wp & (MK_LBUTTON | MK_MBUTTON | MK_RBUTTON)) != 0;
    if (mb_win_route_on_view_took_mouse(&ws->canvas_hovered, is_move, is_down, buttons_held)) {
      pointer_by(0, 7, -1, -1, 0);
    }
    if (is_move && !ws->tracking_leave) {
      TRACKMOUSEEVENT t = {sizeof t, TME_LEAVE, h, 0};
      ws->tracking_leave = TrackMouseEvent(&t) ? 1 : 0;
    }
    return 0;
  }
  if (h == ws->h && (msg == WM_SETTINGCHANGE || msg == WM_DWMCOMPOSITIONCHANGED)) {
    int previous = ws->top_inset_px;
    if (win_refresh_top_inset(ws) != previous) ws->want_frame = 1;
  }
  if ((msg == WM_SETTINGCHANGE || msg == WM_DISPLAYCHANGE || msg == WM_POWERBROADCAST ||
       msg == WM_WTSSESSION_CHANGE || msg == WM_DWMCOMPOSITIONCHANGED) &&
      h == hwnd) {
    mb_win_panel_backdrop_invalidate_support();
    for (int k = 0; k < MB_WINS; ++k)
      if (win_slots[k].backdrop_want || win_slots[k].backdrop || win_slots[k].backdrop_rect_on ||
          win_slots[k].corner_radius > 0.0)
        win_panel_changed(k);
  }
  if (msg == WM_MB_PANEL_SYNC) {
    for (int k = 0; k < MB_WINS; ++k)
      if (win_slots[k].h == h && win_slots[k].panel_dirty) win_panel_resync(k);
    return 0;
  }
  LRESULT taken = 0;
  // (the run's life is its first window's: a window beside it only closes, and tells the run its state may have changed)
  if (h != hwnd) {
    switch (msg) {
      // (the app started again hands over to the window FindWindowW finds first, in Z order: a panel kept hidden above
      // the first window is one; taken for the run all the same, the first brought back: win_handover.h)
      case WM_COPYDATA:
        return life_handed((const COPYDATASTRUCT *)lp);
      // (its person's: asked of the app, not the one posted as the app itself closes it, op 3)
      case WM_CLOSE:
        if (!ws->closing && window_close_cb && !window_close_cb(win_active)) return 0;
        break;
      case WM_ACTIVATEAPP:
        win_sync_resign_levels(wp != 0);
        post_app(WM_MB_STATE, 0, 0);
        break;
      case WM_ACTIVATE:
        if (LOWORD(wp) == WA_INACTIVE) {
          // User switched away from our panel (to either an external app where lp==NULL or another window of ours):
          // drop saved restore_fg so hiding later never yanks focus away from the user's new foreground window.
          int k = win_of(h);
          if (k >= 0 && k < MB_WINS) {
            mb_non_mod_keys_clear(&win_slots[k].phys_non_mod_keys);
            if (k == win_active) {
              win_reconcile_right_down(0);
              win_held_release_all();
            } else {
              int back = win_active;
              win_use(k);
              win_reconcile_right_down(0);
              win_held_release_all();
              win_put_back(back);
            }
          }
          if (k > 0 && k < MB_WINS) {
            win_slots[k].restore_fg = NULL;
          }
          if (win_active > 0) {
            char b[64];
            int bn = snprintf(b, sizeof b, "{\"window_blur\":%d}", win_active);
            if (bn > 0 && (size_t)bn < sizeof b) mb_post("system", b, (size_t)bn, NULL, 0);
          }
          if (lp == 0 && (GetWindowLongW(h, GWL_STYLE) & WS_CHILD) == 0) {
            win_sync_resign_levels_inactive();
          }
        }
        post_app(WM_MB_STATE, 0, 0);
        break;
      case WM_SHOWWINDOW:
      case WM_SIZE:
        post_app(WM_MB_STATE, 0, 0);
        break;
      case WM_DESTROY:
        if (lock_win == win_active) lock_set(0);
        if (sizing && sizing_win == win_active) {
          sizing = 0;
          sizing_win = -1;
          mb_render_set_window_resizing(win_active, 0);
          mb_render_set_sizing(0);
        }
        win_closed(win_active);
        return 0;
    }
  } else if (life_message(msg, wp, lp, &taken)) {
    return taken;
  }
  if (msg == WM_ACTIVATE && LOWORD(wp) == WA_INACTIVE && h == hwnd) {
    int back = win_active;
    win_use(0);
    win_held_release_all();
    win_put_back(back);
  }
  // the taskbar's button made anew (the window shown again from its tray): its number put on it again
  if (taskbar_button_made && msg == taskbar_button_made) {
    int k = win_of(h);
    if (win_has_taskbar_button(k, h)) {
      if (badge_now_app > 0) badge_worker_started = 1;
      mb_win_badge_ready(h, badge_now_app);
    }
    return 0;
  }
  switch (msg) {
    case WM_WINDOWPOSCHANGING: {
      WINDOWPOS *p = (WINDOWPOS *)lp;
      if (!ws->clear && mb_render_composed(win_active) && !(p->flags & SWP_NOSIZE)) {
        RECT wr;
        if (GetWindowRect(h, &wr) && (p->cx != wr.right - wr.left || p->cy != wr.bottom - wr.top)) {
          p->flags |= SWP_NOCOPYBITS;
        }
      }
      // (shown by a position change, which brings no WM_SHOWWINDOW: drawn first here, at the size it has)
      if ((p->flags & SWP_SHOWWINDOW) && !ws->show_drawn && win_active >= 0) embed_draw_as_shown(win_active);
      break;
    }
    // An inset window: its client area the whole window but the system's frame at its sides and foot (resized there,
    // its shadow, Windows 11's corners), its title bar and top border the app's top row; maximized, without what of it
    // is past the screen's top edge, as the title bar it has not would have been
    case WM_NCCALCSIZE:
      // (filling its monitor: all of it the client's, no frame of the system's)
      if (wp && ws->full_screen) return 0;
      if (ws->inset && wp) {
        NCCALCSIZE_PARAMS *nc = (NCCALCSIZE_PARAMS *)lp;
        LONG top = nc->rgrc[0].top;
        LRESULT r = DefWindowProcW(h, msg, wp, lp);
        if (r != 0) return r;
        nc->rgrc[0].top = top + (IsZoomed(h) ? frame_top(h) : 0);
        return 0;
      }
      break;
    // where an inset window's top row is resized (its frame's thickness at its top, not maximized) and its maximize
    // button (the app's, window_snap: the system's Snap Layouts over it as the pointer rests there); the rest of the
    // top row the app's (it drags the window where it says: mb_host_window_drag)
    case WM_NCHITTEST:
      // (a click-through embedded surface: the pointer the window's under it in the same thread, embed_flags.h)
      if (mb_embed_is_click_through(ws->is_embedded_child, ws->embed_flags)) return HTTRANSPARENT;
      if (ws->is_embedded_child && ws->hit_rects.active && GetCapture() != h && ws->mouse_captured_mask == 0 &&
          !ws->right_down) {
        POINT p = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        ScreenToClient(h, &p);
        double k = win_scale(h);
        if (k <= 0.0) k = 1.0;
        if (!mb_hit_rects_contains(&ws->hit_rects, p.x / k, p.y / k)) return HTTRANSPARENT;
      }
      if (ws->inset && !ws->full_screen) {
        LRESULT hit = DefWindowProcW(h, msg, wp, lp);
        if (hit != HTCLIENT) return hit;
        POINT p = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        ScreenToClient(h, &p);
        int band = frame_top(h);
        if (!IsZoomed(h) && p.y < band) {
          RECT c;
          GetClientRect(h, &c);
          return p.x < band ? HTTOPLEFT : p.x >= c.right - band ? HTTOPRIGHT : HTTOP;
        }
        RECT sr;
        if (snap_rect_px(h, &sr) && PtInRect(&sr, p)) return HTMAXBUTTON;
        return HTCLIENT;
      }
      break;
    // a press on a non-activating embedded surface or a standalone panel with "activateOnPress": false:
    // not activated, the focus stays where it was (the press itself reaches the app as usual)
    case WM_MOUSEACTIVATE: {
      int ma = mb_win_mouse_activate(ws->is_embedded_child, ws->embed_flags, ws->panel, ws->no_activate_on_press);
      if (ma != MB_EMBED_MA_DEFAULT) return ma;
      break;
    }
    case WM_POINTERACTIVATE: {
      int pa = mb_win_pointer_activate(ws->is_embedded_child, ws->panel, ws->no_activate_on_press);
      if (pa != MB_EMBED_MA_DEFAULT) return pa;
      break;
    }
    // the pointer on the app's maximize button, which is the system's for it (HTMAXBUTTON): its Snap Layouts opened by
    // the system's own handling of its hover; its press and its letting go the host's (not the system's, which would
    // draw a button of its own there)
    case WM_NCMOUSEMOVE:
      if (ws->inset) {
        if (!ws->tracking_nc_leave) {
          TRACKMOUSEEVENT t = {sizeof t, TME_LEAVE | TME_NONCLIENT, h, 0};
          ws->tracking_nc_leave = TrackMouseEvent(&t) ? 1 : 0;
        }
        if (!ws->snap_held) snap_set(wp == HTMAXBUTTON ? 1 : 0);
      }
      break;
    case WM_NCMOUSELEAVE:
      ws->tracking_nc_leave = 0;
      if (!ws->snap_held) snap_set(0);
      break;
    case WM_NCLBUTTONDOWN:
    case WM_NCLBUTTONDBLCLK:
      if (ws->inset && wp == HTMAXBUTTON) {
        ws->snap_held = 1;
        SetCapture(h);
        snap_set(2);
        return 0;
      }
      break;
    case WM_NCLBUTTONUP:
      if (ws->inset && wp == HTMAXBUTTON) return 0;
      break;
    case WM_CAPTURECHANGED:
      if ((HWND)lp != h) {
        ws->drag_state = MB_WIN_DRAG_IDLE;
        ws->has_drag_down_at = 0;
        mb_views_capture_lost();
        win_reconcile_right_down(win_logical_rbutton_down());
        if (ws->snap_held) {
          ws->snap_held = 0;
          snap_set(0);
        }
        if (ws->mouse_captured_mask) {
          int mask = ws->mouse_captured_mask;
          ws->mouse_captured_mask = 0;
          if (mask & 1) pointer_by(0, 3, -1, -1, 0);
          if (mask & 2) pointer_by(0, 3, -1, -1, 3);
        }
        if (win_hit_region(ws)) win_hit_rects_refresh_slot(ws);
      }
      break;
    case WM_PAINT: {
      PAINTSTRUCT ps;
      BeginPaint(h, &ps);
      EndPaint(h, &ps);
      if (ws->backdrop && !mb_render_composed(win_active)) win_apply_backdrop(win_active, 0);
      if (win_slot_away(ws)) ws->deferred_frame = 1;
      else {
        ws->want_frame = 1;
        if (embed_mode) embed_schedule_wake();
      }
      return 0;
    }
    case WM_ERASEBKGND:
      if (ws->no_redir) return 1;
      if (ws->backdrop && !ws->clear) {
        RECT rc;
        if (GetClipBox((HDC)wp, &rc) != ERROR && !IsRectEmpty(&rc)) {
          FillRect((HDC)wp, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
        }
      } else if (!ws->clear && ws->bg_brush && mb_render_composed(win_active)) {
        RECT rc;
        if (GetClipBox((HDC)wp, &rc) != ERROR && !IsRectEmpty(&rc)) {
          FillRect((HDC)wp, &rc, ws->bg_brush);
        }
      }
      return 1;
    case WM_APP: ws->want_frame = 1; outside_asked = 1; return 0;  // mb_app_wake
    case WM_MB_POSTED: told_between(MB_OUTSIDE_POSTED, 0); return 0;
    case WM_MB_STREAMED: told_between(MB_OUTSIDE_STREAMED, (int)wp); return 0;
    case WM_MB_PICKED: picks_between(); return 0;
    case WM_MB_TOLD: told_between((int)wp, (int)lp); return 0;
    case WM_MB_CALL: ((void (*)(void *))wp)((void *)lp); return 0;  // mb_app_call
    case WM_MB_DRAG: {
      int should = mb_win_drag_should_dispatch(ws->drag_state, ws->drag_gen, (unsigned int)wp,
                                               GetKeyState(VK_LBUTTON) < 0, GetCapture() == h,
                                               (ws->mouse_captured_mask & 1) != 0);
      if (should) {
        ws->drag_state = MB_WIN_DRAG_IDLE;
        HWND orig_target = embed_mode ? GetAncestor(h, GA_ROOT) : h;
        if (!orig_target) orig_target = h;
        ReleaseCapture();
        int child_ok = IsWindow(h) != 0;
        int slot_ok = child_ok && win_of(h) >= 0;
        int target_ok = orig_target && IsWindow(orig_target) != 0;
        HWND cur_target = child_ok ? (embed_mode ? GetAncestor(h, GA_ROOT) : h) : NULL;
        if (!cur_target && child_ok) cur_target = h;
        if (mb_win_drag_target_still_valid(child_ok, slot_ok, target_ok, cur_target == orig_target)) {
          MbWinDragMsg dm = mb_win_drag_handoff(embed_mode, orig_target == h);
          SendMessageW(orig_target, dm.msg, dm.wp, lp);
        }
      } else if (ws->drag_state == MB_WIN_DRAG_QUEUED && ws->drag_gen == (unsigned int)wp) {
        ws->drag_state = MB_WIN_DRAG_IDLE;
      }
      return 0;
    }
    // Pace DWM between SetWindowPos calls rather than inside WM_SIZE while SetWindowPos is still on the stack,
    // narrowing the window between DirectComposition Commit() and HWND geometry completion before the next drag step.
    case WM_MB_RESIZE_PACE:
      ws->resize_pace_posted = 0;
      if (sizing && win_active == sizing_win) {
        double p0 = ws->resized_in_loop ? mb_now_ms() : 0.0;
        frames_paced_resize();
        if (ws->resized_in_loop) {
          double p_ms = mb_now_ms() - p0;
          if (p_ms > ws->resize_max_pace_ms) ws->resize_max_pace_ms = p_ms;
        }
      }
      return 0;
    case WM_MB_OCC_CHECK:
      win_occlusion_refresh_all();
      return 0;
    // minimized or hidden: what drawing holds beyond its frames given back (glass's levels), made again as it draws
    case WM_SHOWWINDOW:
      if (win_active >= 0) mb_views_window_visible(win_active, wp != 0 && !win_hwnd_minimized(h) && !win_render_suspended());
      // WM_SHOWWINDOW(FALSE) arrives before Win32 clears WS_VISIBLE, so pass `h` explicitly so mb_render_trim_window
      // treats `h` as hidden immediately without waiting for WS_VISIBLE to clear.
      if (!wp) {
        ws->occluded = 0;
        ws->backdrop_rect_visible = 0;
        HWND root_h = ws->is_embedded_child ? GetAncestor(h, GA_ROOT) : h;
        int root_iconic = root_h ? (IsIconic(root_h) != 0) : 0;
        if (mb_win_backdrop_rect_should_release_on_hide(ws->backdrop_rect_on, ws->backdrop_host, ws->backdrop,
                                                        ws->keep_warm, root_iconic, win_render_suspended())) {
          mb_win_panel_backdrop_release(h);
          ws->backdrop_host = 0;
        } else if (ws->backdrop_rect_on && ws->backdrop_host) {
          ws->backdrop_rect_dirty = 1;
        }
        mb_win_defer_frame_on_away(&ws->want_frame, &ws->paced_at, &ws->paced_margin, &ws->deferred_frame,
                                   mb_render_adaptive_settling(win_active));
        // (kept warm: an ordinary hide trims nothing of it, its frame back presented at once with no hold; the
        // renderer passes it by in any other window's trim too, mb_render_trim_all alone takes it)
        if (mb_win_should_trim_on_hide(ws->is_embedded_child, root_iconic, win_render_suspended(), ws->keep_warm)) {
          win_note_trimmed(mb_render_trim_window(h));
        }
      } else if (!IsIconic(h) && !win_render_suspended()) {
        // Restore/redraw on show (standalone/top-level windows were trimmed to 16x16; embedded children stay warm).
        ws->occluded = 0;
        win_sync_scale(h);
        if (ws->backdrop_rect_on && (!ws->backdrop_host || ws->backdrop_rect_dirty)) {
          if (embed_mode && !ws->backdrop_rect_visible) mb_win_panel_backdrop_invalidate_support();
          (void)win_apply_backdrop_rect(win_active);
        }
        mb_win_restore_frame_on_show(&ws->want_frame, &ws->deferred_frame, 1);
        if (embed_mode) embed_schedule_wake();
        win_occlusion_schedule_check();
        if (win_active >= 0) embed_draw_as_shown(win_active);
      } else {
        ws->occluded = 0;
        ws->deferred_frame = 1;
      }
      break;
    case WM_WINDOWPOSCHANGED:
      // (its showing over, or it is let go of: what it was drawn for. Any other change is none of that, SetWindowRgn's
      // own above all, sent back inside as it is taken hold of)
      if (embed_let_go_shown(win_active, (((const WINDOWPOS *)lp)->flags & SWP_SHOWWINDOW) != 0) ||
          (((const WINDOWPOS *)lp)->flags & (SWP_SHOWWINDOW | SWP_HIDEWINDOW))) {
        ws->show_drawn = 0;
      }
      win_occlusion_schedule_check();
      // (shown by a position change (SetWindowPos's SWP_SHOWWINDOW, which may bring no WM_SHOWWINDOW): what it put off
      // while away drawn now, as a showing does)
      if (((const WINDOWPOS *)lp)->flags & SWP_HIDEWINDOW) {
        ws->backdrop_rect_visible = 0;
        HWND root_h = ws->is_embedded_child ? GetAncestor(h, GA_ROOT) : h;
        int root_iconic = root_h ? (IsIconic(root_h) != 0) : 0;
        if (mb_win_backdrop_rect_should_release_on_hide(ws->backdrop_rect_on, ws->backdrop_host, ws->backdrop,
                                                        ws->keep_warm, root_iconic, win_render_suspended())) {
          mb_win_panel_backdrop_release(h);
          ws->backdrop_host = 0;
        } else if (ws->backdrop_rect_on && ws->backdrop_host) {
          ws->backdrop_rect_dirty = 1;
        }
      }
      if ((((const WINDOWPOS *)lp)->flags & SWP_SHOWWINDOW) && !win_slot_away(ws)) {
        if (ws->backdrop_rect_on && (!ws->backdrop_host || ws->backdrop_rect_dirty)) {
          if (embed_mode && !ws->backdrop_rect_visible) mb_win_panel_backdrop_invalidate_support();
          (void)win_apply_backdrop_rect(win_active);
        }
        mb_win_restore_frame_on_show(&ws->want_frame, &ws->deferred_frame, 0);
        if (embed_mode) embed_schedule_wake();
      }
      if (ws->backdrop_rect_on) win_reconcile_backdrop_rect_slot(win_active, ws);
      if (((const WINDOWPOS *)lp)->flags & (SWP_SHOWWINDOW | SWP_HIDEWINDOW)) {
        post_app(WM_MB_STATE, 0, 0);
      }
      if (win_sync_scale(h)) {
        if (win_slot_away(ws)) ws->deferred_frame = 1;
        else {
          ws->want_frame = 1;
          if (embed_mode) embed_schedule_wake();
        }
      }
      break;
    case WM_MOVE:
      win_occlusion_schedule_check();
      if (win_hit_region(ws)) win_hit_rects_refresh_slot(ws);
      if (h == hwnd && !sizing && render_ready && !IsIconic(h)) place_keep();
      break;
    case WM_SIZE:
      win_refresh_top_inset(ws);
      win_sync_scale(h);
      if (wp != SIZE_MINIMIZED) win_sync_panel(win_active, ws);
      if (win_hit_region(ws)) win_hit_rects_refresh_slot(ws);
      if (h == hwnd && !sizing && render_ready && (wp == SIZE_MAXIMIZED || wp == SIZE_RESTORED)) place_keep();
      if (win_active >= 0 && wp != SIZE_MINIMIZED && LOWORD(lp) > 0 && HIWORD(lp) > 0)
        mb_render_sync_own_hwnd(win_active, (int)LOWORD(lp), (int)HIWORD(lp));
      // (the first, put away minimized, restored from the taskbar: out again, as bring_back has it)
      if (h == hwnd && mb_win_put_away_sized(&first_put_away, wp == SIZE_MINIMIZED, IsWindowVisible(h) != 0))
        tell_state();
      if (win_active >= 0) {
        int occ_hidden = (!looked_at_run() && !ws->is_embedded_child && ws->occluded) ? 1 : 0;
        mb_views_window_visible(win_active, wp != SIZE_MINIMIZED && IsWindowVisible(h) && !win_render_suspended() &&
                                                !occ_hidden);
      }
      if (wp == SIZE_MINIMIZED) {
        ws->occluded = 0;
        ws->backdrop_rect_visible = 0;
        if (ws->backdrop_rect_on && ws->backdrop_host && !ws->backdrop) {
          mb_win_panel_backdrop_release(h);
          ws->backdrop_host = 0;
        }
        mb_win_defer_frame_on_away(&ws->want_frame, &ws->paced_at, &ws->paced_margin, &ws->deferred_frame,
                                   mb_render_adaptive_settling(win_active));
        win_note_trimmed(mb_render_trim());
      } else if (IsWindowVisible(h) && !win_render_suspended()) {
        int occ_hidden = (!looked_at_run() && !ws->is_embedded_child && ws->occluded) ? 1 : 0;
        if (!occ_hidden) mb_win_restore_frame_on_show(&ws->want_frame, &ws->deferred_frame, 1);
        else ws->deferred_frame = 1;
        win_occlusion_schedule_check();
        // Embedded child HWNDs never receive WM_ENTERSIZEMOVE from the host top-level window.
        // Once initial surface registration has completed (`ready_for_sync_resize`), bucket the
        // swap chain for the 180 ms active resize burst, present synchronously so bounds & GPU
        // pixels stay atomic with SetWindowPos, and schedule a single post-settle reconcile back
        // to exact (pw, ph) so partial-damage Present1 dirty rects resume immediately after resize.
        // (never inside a frame drawn already, a tick's or one drawn at once: its want_frame above drawn next beat)
        if (ws->is_embedded_child && ws->ready_for_sync_resize && render_ready && !sizing &&
            LOWORD(lp) > 0 && HIWORD(lp) > 0 && mb_win_embed_sync_draw_enter(&embed_sched, draw_depth, frame_depth)) {
          double reconcile_at = mb_now_ms() + 180.0;
          ws->embed_resize_reconcile_at = reconcile_at;
          mb_render_set_window_resizing(win_active, 1);
          ws->last_begin = -1.0;
          draw_frame();
          if (mb_render_last_presented(win_active)) ValidateRect(h, NULL);
          mb_win_embed_tick_leave(&embed_sched);
          embed_sync_timer(0);
          return 0;
        }
        win_size_sync(h, wp, lp, occ_hidden);
        if (embed_mode) embed_schedule_wake();
      } else {
        ws->deferred_frame = 1;
      }
      if (sizing && win_active == sizing_win && wp != SIZE_MINIMIZED) {
        double now_ms = mb_now_ms();
        if (!ws->resized_in_loop) {
          ws->resized_in_loop = 1;
          ws->resize_start_ms = now_ms;
          ws->resize_frames = 0;
          ws->resize_rb_start = mb_render_resize_buffers_count();
          ws->resize_max_set_ms = 0.0;
          ws->resize_max_frame_ms = 0.0;
          ws->resize_max_present_ms = 0.0;
          ws->resize_max_pace_ms = 0.0;
          mb_render_set_window_resizing(win_active, 1);
        }
        ws->last_resize_ms = now_ms;
        ws->resize_frames++;
        reset_all_last_begin();
        draw_frame();
        // SWP_NOCOPYBITS invalidates the client rect on every SetWindowPos; once draw_frame() has presented the
        // opaque DirectComposition frame at the new size, validate the HWND to avoid a redundant WM_PAINT ->
        // CPU GDI FillRect -> want_frame=1 -> WM_TIMER duplicate redraw.
        if (mb_render_last_presented(win_active)) ValidateRect(h, NULL);
        if (!ws->resize_pace_posted) {
          ws->resize_pace_posted = 1;
          if (!PostMessageW(h, WM_MB_RESIZE_PACE, 0, 0)) ws->resize_pace_posted = 0;
        }
      }
      return 0;
    case WM_ENTERSIZEMOVE:
      sizing = 1;
      sizing_win = win_active;
      ws->resize_pace_posted = 0;
      ws->resized_in_loop = 0;
      ws->last_resize_ms = 0.0;
      ws->resize_frames = 0;
      mb_render_set_window_resizing(win_active, 0);
      mb_render_set_sizing(1);
      reset_all_last_begin();
      SetTimer(h, 1, 16, NULL);
      return 0;
    case WM_EXITSIZEMOVE:
      sizing = 0;
      sizing_win = -1;
      ws->resize_pace_posted = 0;
      mb_render_set_window_resizing(win_active, 0);
      mb_render_set_sizing(0);
      if (ws->resized_in_loop) {
        if (ws->resize_frames > 0) {
          const wchar_t *trace_env = mb_win_env(L"INVAR_RESIZE_TRACE");
          int trace_on = trace_env && *trace_env && *trace_env != L'0';
          if (trace_on || logs_perf_on || ws->resize_max_frame_ms >= 20.0) {
            double dur = mb_now_ms() - ws->resize_start_ms;
            double fps = dur > 1.0 ? ((double)ws->resize_frames * 1000.0 / dur) : 0.0;
            uint32_t rb = mb_render_resize_buffers_count() - ws->resize_rb_start;
            char line[256];
            int ln = snprintf(line, sizeof line,
                              "win_resize frames=%d rb=%u dur=%.1fms fps=%.1f max_set=%.2fms max_frame=%.2fms "
                              "max_present=%.2fms max_pace=%.2fms",
                              ws->resize_frames, (unsigned)rb, dur, fps, ws->resize_max_set_ms,
                              ws->resize_max_frame_ms, ws->resize_max_present_ms, ws->resize_max_pace_ms);
            if (ln > 0 && (size_t)ln < sizeof line) {
              if (logs_perf_on) logs_line(LOGS_PERF, line, (size_t)ln);
              if (trace_on || ws->resize_max_frame_ms >= 20.0) logs_line(LOGS_LOG, line, (size_t)ln);
              if (trace_on) {
                fprintf(stderr, "%s\n", line);
                fflush(stderr);
              }
            }
          }
        }
        ws->resized_in_loop = 0;
        ws->last_resize_ms = 0.0;
        ws->resize_frames = 0;
        // Reconcile any over-allocated DirectComposition swap chain back to exact client pixels and restore canvas.
        ws->want_frame = 1;
      }
      reset_all_last_begin();
      KillTimer(h, 1);
      // (the first's place kept as it was moved or sized: not a window beside it's)
      if (h == hwnd) place_keep();
      return 0;
    case WM_TIMER:
      if (wp == MB_PHYS_CTRL_TIMER_ID) {
        win_phys_ctrl_due(&ws->phys, win_active, h, mods_told(), ws->marked_len > 0);
        return 0;
      }
      if (wp == MB_SECRET_OFF_TIMER_ID) {
        if (secret_off_pending) secret_off(0);
        return 0;
      }
      // (a window being closed: nothing of it drawn, stepped or presented, its WM_CLOSE to come)
      if (ws->closing) return 0;
      // (inside the system's move or size loop, its window's frames: the others' as the loop ends)
      mb_wake_slots_due(&wakes, mb_now_ms(), wake_met, NULL);
      if (ws->paced_at >= 0.0 && mb_now_ms() >= ws->paced_at) {
        if (win_slot_away(ws)) {
          mb_win_defer_frame_on_away(&ws->want_frame, &ws->paced_at, &ws->paced_margin, &ws->deferred_frame, 0);
        } else {
          ws->paced_at = -1.0;
          ws->paced_margin = 0.0;
          ws->want_frame = 1;
        }
      }
      // While WM_SIZE is actively driving live-resize frames, defer WM_TIMER redraws and adaptive glass steps
      // so the 16 ms timer does not steal vblanks mid-drag; once dragging pauses (>= 50 ms) or ends, they resume.
      if (sizing && win_active == sizing_win && ws->resized_in_loop &&
          (mb_now_ms() - ws->last_resize_ms) < 50.0) {
        return 0;
      }
      if (ws->want_frame) {
        reset_all_last_begin();
        draw_frame();
        if (sizing && win_active == sizing_win) frames_paced_resize();
        else frames_paced();
      } else if (mb_render_adaptive_settling(win_active)) {
        if (win_slot_away(ws)) {
          ws->deferred_frame = 1;
        } else {
          int step_res = mb_render_adaptive_step(win_active);
          if (step_res > 0) {
            if (sizing && win_active == sizing_win) frames_paced_resize();
            else frames_paced();
          } else if (step_res < 0) {
            ws->want_frame = 1;
            reset_all_last_begin();
            draw_frame();
            if (sizing && win_active == sizing_win) frames_paced_resize();
            else frames_paced();
          }
        }
      }
      return 0;
    case WM_DISPLAYCHANGE:
      mb_render_display_changed();
      if (mb_win_should_emit_display_changed(
              msg, (uintptr_t)wp, (h == hwnd || (!hwnd && ws == &win_slots[0])) ? 1 : 0,
              WM_DISPLAYCHANGE, WM_SETTINGCHANGE, (uintptr_t)SPI_SETWORKAREA)) {
        mb_post("system", MB_DISPLAY_CHANGED_JSON, MB_DISPLAY_CHANGED_JSON_LEN, NULL, 0);
      }
      if (win_slot_away(ws)) ws->deferred_frame = 1;
      else ws->want_frame = 1;
      break;
    case WM_DPICHANGED: {
      RECT *r = (RECT *)lp;
      // (an overlay keeps its monitor's rcMonitor: the suggested rect keeps its logical size and spills over)
      if (!ws->is_overlay)
        SetWindowPos(h, NULL, r->left, r->top, r->right - r->left, r->bottom - r->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
      win_sync_scale(h);
      win_sync_panel(win_active, ws);
      if (win_hit_region(ws)) win_hit_rects_refresh_slot(ws);
      win_refresh_top_inset(ws);
      mb_win_tip_rescale(&ws->tip, h, ws->scale, ws->top_inset_px);
      int k = win_of(h);
      if (badge_now_app > 0 && win_has_taskbar_button(k, h)) {
        badge_worker_started = 1;
        mb_win_badge_dpi(h, badge_now_app, (unsigned)HIWORD(wp));
      }
      if (win_slot_away(ws)) ws->deferred_frame = 1;
      else {
        ws->want_frame = 1;
        if (embed_mode) embed_schedule_wake();
      }
      return 0;
    }
    case WM_DPICHANGED_AFTERPARENT:
      win_sync_scale(h);
      win_sync_panel(win_active, ws);
      if (win_slot_away(ws)) ws->deferred_frame = 1;
      else {
        ws->want_frame = 1;
        if (embed_mode) embed_schedule_wake();
      }
      return 0;
    case WM_GETOBJECT: {
      intptr_t r;
      if (mb_win_allow_uia_getobject(win_active, ws != NULL, ws ? ws->is_overlay : 0, ws ? ws->closing : 0) &&
          mb_a11y_object(h, wp, lp, &r))
        return (LRESULT)r;
      break;
    }
    case WM_POINTERDOWN:
    case WM_POINTERUPDATE:
    case WM_POINTERUP:
    case WM_POINTERCAPTURECHANGED:
      if (touch(h, msg, wp)) return 0;
      break;
    case WM_LBUTTONDOWN: {
      ws->drag_state = MB_WIN_DRAG_IDLE;
      POINT down_pt = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
      if (ClientToScreen(h, &down_pt)) {
        ws->drag_down_at = down_pt;
        ws->has_drag_down_at = 1;
      } else {
        ws->has_drag_down_at = 0;
      }
      if (mb_win_route_should_clear_snap_on_client_mouse(ws->snap_state, ws->snap_held)) snap_set(0);
      ws->canvas_hovered = 1;
      ws->mouse_captured_mask |= 1;
      SetCapture(h);
      win_canvas_pressed_at(h, lp);
      pointer(0, lp);
      ws->has_drag_down_at = 0;
      return 0;
    }
    case WM_MOUSEMOVE:
      if (ws->drag_state == MB_WIN_DRAG_PENDING) {
        if (!(wp & MK_LBUTTON) || GetCapture() != h || !(ws->mouse_captured_mask & 1)) {
          ws->drag_state = MB_WIN_DRAG_IDLE;
        } else {
          POINT cur = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
          if (ClientToScreen(h, &cur) &&
              mb_win_embed_drag_moved(ws->drag_state, 1, ws->drag_at.x, ws->drag_at.y, cur.x, cur.y)) {
            ws->drag_state = MB_WIN_DRAG_QUEUED;
            ws->drag_gen++;
            if (PostMessageW(h, WM_MB_DRAG, (WPARAM)ws->drag_gen, MAKELPARAM(cur.x, cur.y))) return 0;
            ws->drag_state = MB_WIN_DRAG_PENDING;
          }
        }
      }
      if (mb_win_route_should_clear_snap_on_client_mouse(ws->snap_state, ws->snap_held)) snap_set(0);
      ws->canvas_hovered = 1;
      if (!ws->tracking_leave) {
        TRACKMOUSEEVENT t = {sizeof t, TME_LEAVE, h, 0};
        ws->tracking_leave = TrackMouseEvent(&t) ? 1 : 0;
      }
      pointer(1, lp);
      if (win_hit_region(ws)) win_hit_rects_refresh_slot(ws);
      return 0;
    case WM_MOUSELEAVE:
      ws->tracking_leave = 0;
      if (mb_win_route_on_canvas_mouse_leave(&ws->canvas_hovered, ws->mouse_captured_mask, ws->right_down)) {
        pointer_by(0, 7, -1, -1, 0);
      }
      if (win_hit_region(ws)) win_hit_rects_refresh_slot(ws);
      return 0;
    case WM_RBUTTONDOWN:
      ws->canvas_hovered = 1;
      win_canvas_pressed_at(h, lp);
      ws->right_down = 1;
      pointer_button(0, lp, 2);
      return 0;
    case WM_RBUTTONUP:
      if (ws->right_down) pointer_button(2, lp, 2);
      ws->right_down = 0;
      win_canvas_sync_after_up(h, wp, lp);
      if (win_hit_region(ws)) win_hit_rects_refresh_slot(ws);
      return 0;
    // the middle button: the host's 3, down and up, held as the primary is (the window's till it is let go)
    case WM_MBUTTONDOWN:
      ws->canvas_hovered = 1;
      ws->mouse_captured_mask |= 2;
      SetCapture(h);
      win_canvas_pressed_at(h, lp);
      pointer_button(0, lp, 3);
      return 0;
    case WM_MBUTTONUP: {
      int held = (ws->mouse_captured_mask & 2) != 0;
      ws->mouse_captured_mask &= ~2;
      if (!ws->mouse_captured_mask && !(wp & (MK_LBUTTON | MK_RBUTTON)) && GetCapture() == h) {
        ReleaseCapture();
      }
      if (mb_embed_canvas_takes_up(ws->is_embedded_child, ws->embed_flags, held)) {
        pointer_button(2, lp, 3);
      }
      win_canvas_sync_after_up(h, wp, lp);
      if (win_hit_region(ws)) win_hit_rects_refresh_slot(ws);
      return 0;
    }
    case WM_INPUT:
      if (lock_win >= 0) lock_input(h, lp);
      win_hit_rects_refresh_all();
      break;
    case WM_CONTEXTMENU: return 0;
    case WM_SETCURSOR:
      if (LOWORD(lp) == HTCLIENT) {
        win_sync_scale(h);
        POINT p;
        GetCursorPos(&p);
        ScreenToClient(h, &p);
        HCURSOR page = (HCURSOR)mb_views_cursor(p.x / ws->scale, (p.y - ws->top_inset_px) / ws->scale);
        SetCursor(page ? page : LoadCursor(NULL, cursor_name(ws->cursor_kind)));
        return TRUE;
      }
      break;
    case WM_GETMINMAXINFO: {
      MINMAXINFO *mm = (MINMAXINFO *)lp;
      if (invar_getenv("INVAR_WIN")) {
        if (mm->ptMaxTrackSize.x < 4096) mm->ptMaxTrackSize.x = 4096;
        if (mm->ptMaxTrackSize.y < 4096) mm->ptMaxTrackSize.y = 4096;
      }
      // the least the app asked for (@hostapi.window_setup, or the spec the window was opened with: its slot's), as a
      // client area at the window's scale
      if (ws->min_w > 0 || ws->min_h > 0) {
        UINT dpi = GetDpiForWindow(h);
        double k = win_scale(h);
        RECT r = {0, 0, (LONG)lround(ws->min_w * k), (LONG)lround(ws->min_h * k)};
        window_for_client_top(&r, dpi, ws->inset, win_normal_top_inset(ws));
        mm->ptMinTrackSize.x = r.right - r.left;
        mm->ptMinTrackSize.y = r.bottom - r.top;
      }
      return 0;
    }
    case WM_LBUTTONUP: {
      ws->drag_state = MB_WIN_DRAG_IDLE;
      ws->has_drag_down_at = 0;
      // (a click-through surface's canvas: only the up of a down it holds, none without its down; one of a press
      // click-through cancelled never reaches here, wndproc_here's entry swallows it)
      int held = (ws->mouse_captured_mask & 1) != 0;
      ws->mouse_captured_mask &= ~1;
      if (!ws->mouse_captured_mask && GetCapture() == h) ReleaseCapture();
      if (mb_embed_canvas_takes_up(ws->is_embedded_child, ws->embed_flags, held)) pointer(2, lp);
      win_canvas_sync_after_up(h, wp, lp);
      if (win_hit_region(ws)) win_hit_rects_refresh_slot(ws);
      return 0;
    }
    case WM_MOUSEWHEEL: wheel(wp, lp, 0); return 0;
    case WM_MOUSEHWHEEL: wheel(wp, lp, 1); return 0;
    case WM_SYSCOMMAND:
      if (!(GetWindowLongPtrW(h, GWL_STYLE) & WS_CHILD) &&
          mb_win_suppress_bare_keymenu(wp, lp, GetMenu(h) != NULL))
        return 0;
      break;
    case WM_KEYDOWN:
      ws->syskey_consumed = 0;
      if (win_dispatch_vk_down(h, wp, lp, 0)) return 0;
      break;
    case WM_SYSKEYDOWN: {
      int consumed = win_dispatch_vk_down(h, wp, lp, 1);
      ws->syskey_consumed = consumed ? 1 : 0;
      if (consumed) return 0;
      break;
    }
    case WM_KEYUP:
    case WM_SYSKEYUP:
      ws->syskey_consumed = 0;
      if (win_dispatch_vk_up(wp, lp, msg == WM_SYSKEYUP)) return 0;
      break;
    case WM_SYSCHAR: {
      int consumed = ws->syskey_consumed;
      ws->syskey_consumed = 0;
      int key_catching_active = ws->key_catching && ws->ime_active && ws->marked_len == 0;
      if (mb_win_syschar_suppress((uint32_t)wp, mods_now(), key_catching_active, win_root_has_menu(h), consumed))
        return 0;
      break;
    }
    case WM_MB_CAUGHT_KEY:
      if (catch_canvas()) mb_cb.key(win_active, (int32_t)wp, (int32_t)lp);
      return 0;
    // (a key the hook kept from the shell, as its message would have been, the modifiers held then in its repeat count)
    case WM_MB_CAUGHT_PHYS:
      win_phys_message(&ws->phys, win_active, h, wp, lp, !(lp & (1L << 31)), ws->phys.on && catch_canvas(),
                       (int32_t)(lp & 0xF), ws->marked_len > 0);
      return 0;
    case WM_MB_CAUGHT_KEY_UP:
      if (outside_cb && wp) outside_cb(MB_OUTSIDE_KEY_UP, (int32_t)wp, (int32_t)lp);
      return 0;
    case WM_XBUTTONUP:
      if (GET_XBUTTON_WPARAM(wp) == XBUTTON1) {
        if (go_back()) return TRUE;
        break;
      } else if (GET_XBUTTON_WPARAM(wp) == XBUTTON2) {
        mb_cb.key(win_active, 40, 0);
        return TRUE;
      }
      break;
    case WM_CHAR:
      frame_before_key();
      char_in((WCHAR)wp);
      return 0;
    case WM_SETFOCUS:
      // (embedded, the app's window takes no top-level broadcast nor WM_ACTIVATEAPP: what pointing devices the machine
      // has is read again as its surface takes the focus)
      if (embed_mode) win_pointer_kinds_reread();
      if (render_ready) mb_cb.key(win_active, 0, mods_told());
      catch_keys_focus(1);
      ime_sync();
      ws->caret_px = 0;  // (whatever caret the thread had was another window's: ime_place makes this one's)
      if (ws->ime_active) ime_place();
      mb_views_focus_back(win_active);
      return 0;
    case WM_KILLFOCUS:
      // (the pointer it held let go of, seen again)
      ws->syskey_consumed = 0;
      mb_non_mod_keys_clear(&ws->phys_non_mod_keys);
      win_reconcile_right_down(0);
      if (lock_win == win_active) lock_set(0);
      if (render_ready) {
        if (outside_cb) outside_cb(MB_OUTSIDE_SPACE, 0, 0);
        win_held_release_all();
        mb_cb.key(win_active, 0, 0);
      }
      catch_keys_focus(0); DestroyCaret(); ws->caret_px = 0; return 0;
    case WM_IME_SETCONTEXT:
      // we draw the composition ourselves; the system draws the candidates
      lp &= ~(LPARAM)ISC_SHOWUICOMPOSITIONWINDOW;
      break;
    case WM_IME_REQUEST:
      if (wp == IMR_QUERYCHARPOSITION && ime_char_position(h, (IMECHARPOSITION *)lp)) return 1;
      break;
    case WM_IME_STARTCOMPOSITION: ime_place(); return 0;
    case WM_IME_COMPOSITION: ime_composition(lp); return 0;
    case WM_IME_ENDCOMPOSITION:
      if (ws->marked_len) ime_compose(NULL, 0, 0);
      return 0;
    case WM_DESTROY:
      if (ws->backdrop_host) {
        mb_win_panel_backdrop_release(h);
        ws->backdrop_host = 0;
      }
      mb_capture_surface_closed(-1);
      win_unhook_fg_event_hook();
      mb_win_occ_stop();
      win_slots[0].top_inset_px = win_slots[0].normal_top_inset_px = 0;
      win_bg_free(&win_slots[0]);
      mb_hit_rects_free(&win_slots[0].hit_rects);
      (void)win_sync_raw_mouse();
      win_quit_clean(0);
      return 0;
  }
  return DefWindowProcW(h, msg, wp, lp);
}

// ---------------------------------------------------------------------------
// Scripted runs (INVAR_SCRIPT=ime|shot): drive the same paths an input method
// takes and save snapshots, as the macOS host does.

static void shot(const char *name) {
  if (!shot_dir) return;
  wchar_t p[1024];
  _snwprintf(p, 1024, L"%ls\\%hs.png", shot_dir, name);
  p[1023] = 0;
  int ok = mb_render_snapshot(p);
  char u[2048];
  WideCharToMultiByte(CP_UTF8, 0, p, -1, u, sizeof u, NULL, NULL);
  fprintf(stdout, "SHOT %s %s\n", u, ok ? "ok" : "failed");
  // INVAR_SHOT_SCREEN=1: also what the screen shows (<name>-screen.png)
  const char *sc = invar_getenv("INVAR_SHOT_SCREEN");
  if (sc && *sc == '1') {
    _snwprintf(p, 1024, L"%ls\\%hs-screen.png", shot_dir, name);
    p[1023] = 0;
    fprintf(stdout, "SHOT screen %s\n", mb_screen_snapshot(hwnd, p) ? "ok" : "failed");
  }
  fflush(stdout);
}

static void run_script_step(int step) {
  double h = ws->frame_h;
  if (strcmp(script, "ime") == 0) {
    switch (step) {
      case 20: shot("01-start"); break;
      case 21:  // click the composer
        mb_cb.pointer(win_active, 0, 120, h - 30, 0);
        mb_cb.pointer(win_active, 2, 120, h - 30, 0);
        break;
      case 30: ime_compose(L"ni'hao", 6, 6); break;
      case 40: shot("02-composing"); break;
      case 41: ime_commit(L"\x4f60\x597d", 2); break;  // 你好
      case 42: ime_commit(L"\xff0cMoonBit ", 9); break;  // ，MoonBit
      case 43: ime_compose(L"shi'jie", 7, 3); break;
      case 50: shot("03-composing-2"); break;
      case 51: ime_commit(L"\x4e16\x754c \xd83d\xdc4b", 5); break;  // 世界 👋
      case 60: shot("04-typed"); break;
      case 61: mb_cb.key(win_active, 7, 0); break;
      case 100: shot("05-sent"); break;
      case 101:
        for (int i = 0; i < 40; i++) mb_cb.wheel(win_active, 300, 300, 0, -120, 0);
        break;
      case 140: shot("06-scrolled"); break;
      case 141: exit(0);
    }
    ws->want_frame = 1;
  } else if (strcmp(script, "photos") == 0) {
    // decodes take a while: a shot once they have had some, then the keys
    // that scroll the list under the pointer, as a keyboard sends them
    static int phase;
    static double at;
    double now = mb_now_ms();
    if (!at) at = now;
    if (now - at > 4000) {
      at = now;
      char name[16];
      snprintf(name, sizeof name, "photos-%d", phase + 1);
      shot(name);
      fprintf(stdout, "memory at %s: %.1f MB\n", name, mb_host_mem_bytes() / 1048576.0);
      fflush(stdout);
      mb_cb.pointer(win_active, 1, 300, 300, 0);
      if (phase == 0) for (int i = 0; i < 3; i++) SendMessageW(hwnd, WM_KEYDOWN, VK_NEXT, 0);
      if (phase == 1) SendMessageW(hwnd, WM_KEYDOWN, VK_END, 0);
      if (phase == 2) exit(0);
      phase++;
    }
    ws->want_frame = 1;
  } else if (strcmp(script, "shot") == 0) {
    // from the 30th frame, once the native views have opened (loaded or failed) and their pictures are taken anew;
    // 30 s at most
    static int snapped, done;
    static double since;
    if (step >= 30 && !done) {
      if (!since) since = mb_now_ms();
      int late = mb_now_ms() - since > 30000;
      if (late || !mb_views_busy()) {
        if (!snapped && mb_views_count() > 0 && !late) {
          mb_views_snap_all();
          snapped = 1;
        } else {
          if (late) fprintf(stdout, "shot: native views still busy after 30 s\n");
          shot(invar_getenv("INVAR_SHOT_NAME") ? invar_getenv("INVAR_SHOT_NAME") : "main");
          done = step;
        }
      }
    } else if (done && step > done) {
      exit(0);
    }
    ws->want_frame = 1;
  }
}

// ---------------------------------------------------------------------------
// The host API the app calls

static void roles_begin(void);
static HMONITOR win_monitor_at_cursor(void);
static void win_on_gpu_reset(void) { mb_app_told(MB_OUTSIDE_GPU_RESET, 0); }

void mb_host_run(moonbit_string_t title, mb_frame_fn frame, mb_pointer_fn pointer_fn,
                 mb_wheel_fn wheel_fn, mb_key_fn key, mb_text_fn text) {
  mb_cb = (mb_callbacks){frame, pointer_fn, wheel_fn, key, text};
  win_loop_tid = GetCurrentThreadId();
  // (hotkeys set on another thread before this loop began: their window's messages pumped by none, so never fired)
  if (hk_hwnd && GetWindowThreadProcessId(hk_hwnd, NULL) != win_loop_tid)
    fprintf(stderr, "win: hotkeys were set on a thread other than the app's: they will not fire\n");
  script = invar_getenv("INVAR_SCRIPT");
  shot_dir = invar_wgetenv(L"INVAR_SHOT_DIR");
  // (an app's console is attached in win_life.h life_begin; single-instance/identity/logs run there by
  // default, or here when INVAR_SINGLE_INSTANCE=gui defers GUI lifecycle past CLI argument handling)
  life_ensure_started();
  if (update_startup_check()) return;
  mb_render_warm_start();
  roles_begin();
  SetConsoleOutputCP(CP_UTF8);
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  // (OLE's, for the drop target: COM's single-threaded apartment with it)
  file_drag_ole_ready = SUCCEEDED(OleInitialize(NULL));
  taskbar_button_made = RegisterWindowMessageW(L"TaskbarButtonCreated");

  WCHAR *cls = win_class;
  window_class(cls, 300);
  WNDCLASSEXW wc = {sizeof wc};
  wc.lpfnWndProc = wndproc;
  wc.hInstance = GetModuleHandleW(NULL);
  wc.hCursor = LoadCursor(NULL, IDC_ARROW);
  // the program's own icon (its resource 1), as large and as small as the system shows a window's
  wc.hIcon = own_icon(GetSystemMetrics(SM_CXICON));
  wc.hIconSm = own_icon(GetSystemMetrics(SM_CXSMICON));
  wc.lpszClassName = cls;
  RegisterClassExW(&wc);
  int n = Moonbit_array_length(title);
  WCHAR *given = (WCHAR *)calloc((size_t)n + 1, sizeof(WCHAR));
  memcpy(given, title, (size_t)n * sizeof(WCHAR));
  // (the app's name, as its identity says it, where it has one: what its taskbar button and Alt+Tab show; or the title
  // the app gave it before it was made, mb_host_windows' 5)
  const WCHAR *t = first_title_said ? first_title_said : app_name(given);
  DWORD style = WS_OVERLAPPEDWINDOW;
  // INVAR_WIN=<w>x<h>: the client area's size in points (a phone's, for the narrow layouts); else the app's own
  // (@hostapi.window_setup); 900 x 720 by default
  double ww = setup_w > 0 ? setup_w : 900, wh = setup_h > 0 ? setup_h : 720;
  const char *win = invar_getenv("INVAR_WIN");
  if (win) sscanf(win, "%lfx%lf", &ww, &wh);
  for (int k = 0; k < MB_WINS; k++) win_slots[k].last_begin = -1.0;
  win_slots[0].inset = setup_inset;
  win_slots[0].min_w = setup_min_w;
  win_slots[0].min_h = setup_min_h;
  DWORD ex = (DWORD)mb_win_toplevel_ex_style(0, 0, win_supports_backdrop());
  win_slots[0].no_redir = (ex & WS_EX_NOREDIRECTIONBITMAP) != 0 ? 1 : 0;
  win_making = 0;
  // (made on the pointer's monitor, where the person is, and centred there below unless it is put back where it was
  // left; a run nobody looks at where the system puts it, as ever)
  int start_x = CW_USEDEFAULT, start_y = CW_USEDEFAULT;
  int on_pointer = !looked_at_run();
  HMONITOR start_mon = NULL;
  if (on_pointer) {
    MONITORINFO mi = {0};
    mi.cbSize = sizeof mi;
    start_mon = win_monitor_at_cursor();
    if (start_mon && GetMonitorInfoW(start_mon, &mi)) start_x = mi.rcWork.left, start_y = mi.rcWork.top;
    else on_pointer = 0, start_mon = NULL;
  }
  hwnd = CreateWindowExW(ex, cls, t, style, start_x, start_y, (int)ww, (int)wh, NULL, NULL,
                         wc.hInstance, NULL);
  win_making = -1;
  allow_taskbar_button_msg(hwnd);
  win_slots[0].h = hwnd;
  pre_hand_on(hwnd);
  title_dark_of(hwnd);
  // that client area at the monitor's scale
  UINT dpi = GetDpiForWindow(hwnd);
  ws->scale = win_scale(hwnd);
  RECT r = {0, 0, (LONG)lround(ww * ws->scale), (LONG)lround(wh * ws->scale)};
  window_for_client(&r, dpi, setup_inset);
  // (SWP_FRAMECHANGED: its frame asked for again, an inset window's without the title bar: WM_NCCALCSIZE)
  SetWindowPos(hwnd, NULL, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER | SWP_FRAMECHANGED);
  ImmAssociateContextEx(hwnd, NULL, 0);  // no input method until an editor has focus
  // (an editor's said before the window was made, mb_host_set_ime / mb_host_ime_action: given now; none, nothing)
  ws->ime_associated = 0;
  ime_sync();
  // (where it was last left, an app's: win_life.h place_put_back)
  int show = place_put_back();
  // apply deferred window centering and hidden startup state
  // (none kept to put back: centred on the pointer's monitor as first chosen, at its scale, held to its work area in
  // one move, never another monitor picked by the frame grown past a small one: win_fit_center)
  int startup_centered = 0;
  int startup_custom_frame = mb_first_said_has(&first_said, MB_SAID_FRAME);
  if (on_pointer && !place_put_back_done) {
    window_center_pending = 0;
    if (!win_fit_center(ws, start_mon, ww, wh)) center_hwnd(hwnd);
    ws->scale = win_scale(hwnd);
  } else if (window_center_pending) {
    startup_centered = 1;
    window_center_pending = 0;
    center_hwnd(hwnd);
  }
  // (what the app said of where it is before it was made, in the order said: first_said_done)
  show = first_said_done(0, show);
  mb_start_mark("window made");
  mb_render_set_gpu_reset_cb(win_on_gpu_reset);
  if (!mb_render_init(hwnd)) exit(1);
  if (win_refresh_top_inset(ws) > 0 && !place_put_back_done && !startup_custom_frame &&
      !ws->full_screen && !IsZoomed(hwnd)) {
    if (on_pointer) {
      if (!win_fit_center(ws, start_mon, ww, wh)) center_hwnd(hwnd);
      ws->scale = win_scale(hwnd);
    } else {
      RECT content = {0, 0, (LONG)lround(ww * ws->scale), (LONG)lround(wh * ws->scale)};
      window_for_client_top(&content, GetDpiForWindow(hwnd), setup_inset, ws->top_inset_px);
      SetWindowPos(hwnd, NULL, 0, 0, content.right - content.left, content.bottom - content.top,
                   SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
      if (startup_centered) center_hwnd(hwnd);
    }
  }
  render_ready = 1;
  if (setup_backdrop != 0 && win_apply_backdrop(0, setup_backdrop)) win_backdrop_wanted(0, setup_backdrop);
  mb_start_mark("renderer made");
  // (held: out of sight till the app shows it, mb_host_window_show; shown at once where DWM cannot cloak it)
  if (window_held && !window_shown && !cloak(hwnd, TRUE)) window_shown = 1;
  int held_cloaked = window_held && !window_shown;
  win0_held_show_cmd = held_cloaked ? show : 0;
  win0_held_restore_max = mb_win_held_needs_max_restore(held_cloaked, window_hidden, show);
  if (held_cloaked && !window_hidden && window_to_show &&
      mb_win_held_should_front_on_show(win0_held_show_cmd, win_slots[0].no_activate)) {
    mb_win_front_defer_if_held(1, &win_slots[0].front_on_uncloak);
  }
  // (held out of sight or hidden: clicks pass through it till it is shown, not taken by a window nobody sees)
  win_apply_ignores_mouse(&win_slots[0]);
  if (!window_hidden) ShowWindow(hwnd, mb_win_held_init_show_cmd(held_cloaked, show));
  mb_start_mark(window_hidden || (window_held && !window_shown) ? "kept out of sight" : "shown");
  // (a first window kept hidden from the start draws no frame till it is shown: the views its tree opened made as the
  // loop begins instead)
  if (window_hidden) mb_app_call(after_first_frame_call, NULL);
  life_start(t);
  // (minimized / zoomed / closed and its tip, said before: once the run's start has its tray and title)
  first_said_done(1, show);
  auto_launch_heal();
  drop_start(0);
  win_sync_occ_event_hook();
  free(given);
  ws->want_frame = 1;
  wake_timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                      TIMER_MODIFY_STATE | SYNCHRONIZE);

  for (;;) {
    MSG m, move_msg;
    int has_move = 0;
    double drain_began = mb_now_ms();
    // Coalesce WM_MOUSEMOVE within each message batch before dispatching (flushing before any other message to keep
    // exact ordering), and bound continuous draining once a frame is owed so high-polling-rate mice cannot re-trigger
    // synthesized WM_MOUSEMOVE inside PeekMessageW and starve frames_round().
    while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
      if (m.message == WM_QUIT) {
        win_quit_clean(0);
        return;
      }
      if (m.message == WM_MOUSEMOVE) {
        if (has_move && move_msg.hwnd != m.hwnd) {
          TranslateMessage(&move_msg);
          DispatchMessageW(&move_msg);
        }
        move_msg = m;
        has_move = 1;
      } else {
        if (has_move) {
          has_move = 0;
          TranslateMessage(&move_msg);
          DispatchMessageW(&move_msg);
        }
        TranslateMessage(&m);
        DispatchMessageW(&m);
      }
      if ((any_want_frame() || mb_render_pace_due_ms() >= 0.0) && mb_now_ms() - drain_began >= 4.0) break;
    }
    if (has_move) {
      TranslateMessage(&move_msg);
      DispatchMessageW(&move_msg);
    }
    double now = mb_now_ms();
    mb_wake_slots_due(&wakes, now, wake_met, NULL);
    win_backoffs_tick(now, 0);
    mb_render_pace_tick(now);
    for (int k = 0; k < MB_WINS; k++) {
      if (!win_slot_live(&win_slots[k]) || win_slots[k].closing || win_slots[k].paced_at < 0.0) continue;
      if (win_slot_away(&win_slots[k])) {
        mb_win_defer_frame_on_away(&win_slots[k].want_frame, &win_slots[k].paced_at, &win_slots[k].paced_margin,
                                   &win_slots[k].deferred_frame, 0);
      } else if (now >= win_slots[k].paced_at) {
        win_slots[k].paced_at = -1.0;
        win_slots[k].paced_margin = 0.0;
        win_slots[k].want_frame = 1;
      }
    }
    // (what closed windows drew with let go of once the device is done with it: win_render.cpp mb_render_reap)
    mb_render_reap();
    // (a fence past its limit asked now, whatever window it is of, held or away: win_flight.h mb_win_flight_wake_at)
    if (mb_render_flight_limit_in_ms() == 0.0) mb_render_flight_ask_all();
    flight_trace_say();
    // (each window's that wants one, then the display waited for: win_render.cpp mb_render_pace)
    if (frames_round()) continue;
    // drain pending posted callbacks before sleeping
    if (mb_post_pending()) {
      told_between(MB_OUTSIDE_POSTED, 0);
      if (any_want_frame()) continue;
    }
    // (the frames stopped: the next is no later than its time for what the one before took)
    reset_all_last_begin();
    double next_wake = mb_wake_slots_next(&wakes);
    // (a closed window's resources kept till their fence maps: back to ask it, a beat on for its first second, then
    // longer, a second at most: win_flight.h mb_win_grave_ask_in_ms; no frame asked for it)
    double graves_in = mb_render_graves_ask_in_ms(display_period());
    if (graves_in >= 0.0) {
      double g = mb_now_ms() + graves_in;
      if (next_wake < 0.0 || g < next_wake) next_wake = g;
    }
    // (and by the time a fence in flight reaches its limit: asked then, never a sleep past it)
    next_wake = mb_win_flight_wake_at(next_wake, mb_render_flight_limit_in_ms(), mb_now_ms());
    // (a held window's backoff deadline: woken no later than it, cleared and its frame asked at the next pass; one
    // already past makes the wait below none, back at once)
    for (int k = 0; k < MB_WINS; k++) {
      double bt = win_slots[k].present_backoff_until;
      if (bt > 0.0 && (next_wake < 0.0 || bt < next_wake)) next_wake = bt;
    }
    // (and a window held back till its next frame is due on its display, likewise)
    double due = mb_render_pace_due_ms();
    if (due > 0.0 && (next_wake < 0.0 || due < next_wake)) next_wake = due;
    for (int k = 0; k < MB_WINS; k++) {
      if (!win_slot_live(&win_slots[k]) || win_slots[k].closing || win_slots[k].paced_at < 0.0) continue;
      if (win_slot_away(&win_slots[k])) {
        mb_win_defer_frame_on_away(&win_slots[k].want_frame, &win_slots[k].paced_at, &win_slots[k].paced_margin,
                                   &win_slots[k].deferred_frame, 0);
        continue;
      }
      double sleep_at = win_slots[k].paced_at + win_slots[k].paced_margin;
      if (next_wake < 0.0 || sleep_at < next_wake) next_wake = sleep_at;
    }
    if (next_wake < 0.0) {
      MsgWaitForMultipleObjectsEx(0, NULL, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    } else {
      double rem = next_wake - mb_now_ms();
      if (rem <= 0.0) continue;
      double clamped_ms = mb_frame_pace_clamp_wait_ms(rem, 86400000.0);
      if (wake_timer != NULL && clamped_ms < 200.0) {
        LARGE_INTEGER due;
        LONGLONG ticks = (LONGLONG)ceil(clamped_ms * 10000.0);
        if (ticks < 1) ticks = 1;
        due.QuadPart = -ticks;
        if (SetWaitableTimer(wake_timer, &due, 0, NULL, NULL, FALSE)) {
          DWORD wr = MsgWaitForMultipleObjectsEx(1, &wake_timer, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
          if (wr == WAIT_FAILED) {
            CloseHandle(wake_timer);
            wake_timer = NULL;
            DWORD timeout = (DWORD)ceil(clamped_ms);
            if (timeout >= INFINITE) timeout = INFINITE - 1;
            MsgWaitForMultipleObjectsEx(0, NULL, timeout, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
          }
        } else {
          CloseHandle(wake_timer);
          wake_timer = NULL;
          DWORD timeout = (DWORD)ceil(clamped_ms);
          if (timeout >= INFINITE) timeout = INFINITE - 1;
          MsgWaitForMultipleObjectsEx(0, NULL, timeout, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        }
      } else {
        DWORD timeout = (DWORD)ceil(clamped_ms);
        if (timeout >= INFINITE) timeout = INFINITE - 1;
        MsgWaitForMultipleObjectsEx(0, NULL, timeout, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
      }
    }
  }
}

double mb_host_now(void) { return mb_now_ms(); }

// The time of day (host_native.pion's wall_ms): FILETIME's 100 ns since 1601, from 1970 in ms.
double mb_host_wall_ms(void) {
  FILETIME ft;
  GetSystemTimeAsFileTime(&ft);
  ULARGE_INTEGER u;
  u.LowPart = ft.dwLowDateTime;
  u.HighPart = ft.dwHighDateTime;
  return (double)(u.QuadPart - 116444736000000000ULL) / 10000.0;
}

// how far local time is ahead of UTC then, in minutes (@hostapi.utc_offset_min)
int32_t mb_host_utc_offset_min(double at_ms) {
  __time64_t s = (__time64_t)(at_ms / 1000.0);
  struct tm local, utc;
  if (_localtime64_s(&local, &s) != 0 || _gmtime64_s(&utc, &s) != 0) return 0;
  return (int32_t)((_mkgmtime64(&local) - _mkgmtime64(&utc)) / 60);
}

double mb_host_event_time(void) { return event_t; }

double mb_host_frame_late(void) { return frame_late; }

int32_t mb_host_platform(void) { return 3; }

// A frame asked for: of every window of the run where there are several (what changed may be any's: each draws only
// what changed of its own), else the one.
void mb_host_request_frame(void) {
  int marked = 0;
  for (int k = 0; k < MB_WINS; k++) {
    if (embed_mode && k == 0) continue;
    if (k == 0 || (win_slot_live(&win_slots[k]) && !win_slots[k].closing)) {
      win_slots[k].want_frame = 1;
      outside_owe(&win_slots[k]);
      marked = 1;
    }
  }
  if (embed_mode && marked) embed_schedule_wake();
}

void mb_host_wake_window_after(int wid, double ms) {
  // (the first, not made yet: the run's own wake, kept, its loop waking then: mb_host_wake_after)
  if (wid == 0 && first_held()) {
    mb_host_wake_after(ms);
    return;
  }
  if (wid < 0 || wid >= MB_WINS || (embed_mode && wid == 0) || !win_slot_live(&win_slots[wid]) ||
      win_slots[wid].closing)
    return;
  if (!isfinite(ms) || ms < 0.0) ms = 0.0;
  WinSlot *w = &win_slots[wid];
  double t = mb_now_ms() + ms;
  if (w->paced_at < 0.0 || t < w->paced_at) {
    w->paced_at = t;
    w->paced_margin = 0.0;
  }
  if (embed_mode) embed_sync_timer(0);
}

void mb_host_request_frame_win(int wid) {
  if (wid >= 0 && wid < MB_WINS && !(embed_mode && wid == 0) &&
      (wid == 0 || (win_slot_live(&win_slots[wid]) && !win_slots[wid].closing))) {
    win_slots[wid].want_frame = 1;
    outside_owe(&win_slots[wid]);
    if (embed_mode) embed_schedule_wake();
  }
}

void mb_app_wake(void) {
  if (embed_mode && post_ready()) {
    if (InterlockedCompareExchange(&embed_outside_wake_posted, 1, 0) == 0) {
      if (!PostMessageW(hwnd, WM_APP, 1, 0)) {
        InterlockedExchange(&embed_outside_wake_posted, 0);
      }
    }
    return;
  }
  post_app(WM_APP, 1, 0);
}

// Embedded host mode (Stage 2a): host owns the Win32 message loop and top-level
// windows; Invar renders into child HWNDs (or message-parked HWNDs awaiting
// Chromium NativeViewHost::Attach/SetParent) and pumps frames via WM_APP/timer.
static DWORD g_embed_ui_tid = 0;

void mb_embed_start(mb_frame_fn frame, mb_pointer_fn pointer_fn, mb_wheel_fn wheel_fn,
                    mb_key_fn key, mb_text_fn text) {
  g_embed_ui_tid = GetCurrentThreadId();
  win_loop_tid = g_embed_ui_tid;
  if (embed_mode && embed_msg_hwnd) {
    mb_cb = (mb_callbacks){frame, pointer_fn, wheel_fn, key, text};
    return;
  }
  embed_mode = 1;
  mb_win_embed_sched_reset(&embed_sched);
  InterlockedExchange(&embed_outside_wake_posted, 0);
  InterlockedExchange(&embed_rel_wake_posted, 0);
  mb_render_set_embed_mode(1);
  mb_cb = (mb_callbacks){frame, pointer_fn, wheel_fn, key, text};
  for (int k = 0; k < MB_WINS; k++) win_slots[k].last_begin = -1.0;

  WCHAR *cls = win_class;
  if (!*cls) {
    window_class(cls, 300);
    WNDCLASSEXW wc = {sizeof wc};
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.lpszClassName = cls;
    RegisterClassExW(&wc);
  }
  if (!embed_msg_hwnd) {
    embed_msg_hwnd = CreateWindowExW(0, cls, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, GetModuleHandleW(NULL), NULL);
    pre_hand_on(embed_msg_hwnd);
  }
  mb_render_set_gpu_reset_cb(win_on_gpu_reset);
  if (!render_ready && mb_render_init(NULL)) {
    render_ready = 1;
  }
}

// Whether a frame put off is watched for: an embedded child window's. (A texture surface is shown by a call of the
// host's; a window of the app's own by a message.)
static int embed_owes(const WinSlot *s) {
  return s->h && !s->closing && s->is_embedded_child && !s->is_embedded_texture && s->deferred_frame;
}

// Whether the frame it owes is its first: that one is built off the screen too (draw_frame_here), so not put off. A
// host that hides the surface alone as it attaches it has it hidden before any tick.
static int embed_owes_first(const WinSlot *s) {
  return embed_owes(s) && s->frame_w <= 0 && s->attached_pw > 0 && s->attached_ph > 0;
}

// The frames owed by surfaces off the screen looked at (mb_win_embed_owed_look): asked where one is back, else 1, its
// next look kept.
static int embed_owed_looks(double now) {
  int pending = 0, suspended = win_render_suspended();
  for (int k = 1; k < MB_WINS; k++) {
    WinSlot *s = &win_slots[k];
    if (embed_owes_first(s)) s->want_frame = 1, s->deferred_frame = 0;
    int owes = embed_owes(s);
    if (!owes && s->owed_look_at <= 0.0) continue;
    int did = mb_win_embed_owed_look(owes, suspended, owes ? win_slot_away(s) : 0, now, &s->owed_look_at);
    if (did == MB_EMBED_OWED_DRAW) mb_win_restore_frame_on_show(&s->want_frame, &s->deferred_frame, 0);
    else if (did == MB_EMBED_OWED_WAIT) pending = 1;
  }
  return pending;
}

// A message of window `k`'s over: a frame it owes since asked where it is on the screen (put under another parent, say),
// else looked for from now on. In a tick, the tick's end has it.
static void embed_owed_told(int k) {
  WinSlot *s = &win_slots[k];
  if (!embed_owes(s) || embed_sched.in_tick || win_render_suspended()) return;
  if (!win_slot_away(s) || embed_owes_first(s)) {
    embed_schedule_wake();
  } else if (s->owed_look_at <= 0.0) {
    s->owed_look_at = mb_now_ms() + MB_WIN_EMBED_OWED_LOOK_MS;
    embed_sync_timer(0);
  }
}

// A window of this process minimized, restored, shown or hidden, an embedded surface in it (its root or any between):
// a tick now, and one more just after, as a minimize or restore is told as it is about to be, and the root may be
// another thread's. A tick tells the app what its windows are now (tell_state) and asks a frame owed where it is back:
// Windows tells the surface itself none of this. The surface's windows asked as the event comes: one put under another
// parent since is that one's.
static HWINEVENTHOOK embed_minimize_hook, embed_show_hook;
static double embed_state_look_at;  // (that second tick, ms; 0: none to come)
static void CALLBACK embed_host_window_proc(HWINEVENTHOOK hook, DWORD event, HWND w, LONG id_obj, LONG id_child,
                                            DWORD event_thread, DWORD event_time) {
  (void)hook, (void)event, (void)event_thread, (void)event_time;
  if (!w || id_obj != OBJID_WINDOW || id_child != CHILDID_SELF) return;
  if (!embed_mode) return;
  int any = 0;
  for (int k = 1; k < MB_WINS; k++) {
    WinSlot *s = &win_slots[k];
    if (!s->h || s->closing || !s->is_embedded_child || !IsChild(w, s->h)) continue;
    any = 1;
    if (embed_owes(s)) s->owed_look_at = mb_now_ms() + MB_WIN_EMBED_OWED_SOON_MS;
  }
  if (!any) return;
  embed_state_look_at = mb_now_ms() + MB_WIN_EMBED_OWED_SOON_MS;
  embed_schedule_wake();
}
static void embed_unhook_host_windows(void) {
  if (embed_minimize_hook) UnhookWinEvent(embed_minimize_hook);
  if (embed_show_hook) UnhookWinEvent(embed_show_hook);
  embed_minimize_hook = embed_show_hook = NULL;
  embed_state_look_at = 0.0;
}
static HWINEVENTHOOK embed_hook_events(DWORD first, DWORD last) {
  return SetWinEventHook(first, last, NULL, embed_host_window_proc, GetCurrentProcessId(), 0, WINEVENT_OUTOFCONTEXT);
}
// The hooks held while an embedded child window is open, let go of with the last (closed by the host's detach, or
// destroyed with its parent). Told on this thread as it reads its messages; a host that drives the ticks itself has each
// tick look instead.
static void embed_sync_host_window_hooks(void) {
  int need = 0;
  for (int k = 1; embed_mode && k < MB_WINS && !need; k++)
    need = win_slots[k].h && !win_slots[k].closing && win_slots[k].is_embedded_child;
  if (!need) {
    embed_unhook_host_windows();
    return;
  }
  if (!embed_minimize_hook) embed_minimize_hook = embed_hook_events(EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZEEND);
  if (!embed_show_hook) embed_show_hook = embed_hook_events(EVENT_OBJECT_SHOW, EVENT_OBJECT_HIDE);
}

static double embed_deadlines(int *slot_live, double *paced) {
  for (int k = 0; k < MB_WINS; k++) {
    slot_live[k] = win_slot_live(&win_slots[k]);
    double p = win_slots[k].paced_at;
    double r = win_slots[k].embed_resize_reconcile_at;
    if (r >= 0.0 && (p < 0.0 || r < p)) p = r;
    // (a receipt's retry: its own deadline, as a beat the timer comes back for)
    double rr = win_slots[k].receipt_retry_at;
    if (rr > 0.0 && (p < 0.0 || rr < p)) p = rr;
    // (a held window's backoff deadline, the same)
    double b = win_slots[k].present_backoff_until;
    if (b > 0.0 && (p < 0.0 || b < p)) p = b;
    // (a frame owed off the screen: when it is looked at again)
    double o = win_slots[k].owed_look_at;
    if (o > 0.0 && (p < 0.0 || o < p)) p = o;
    // (one it is to build off the screen, put off: away_frames.h)
    double a = win_slots[k].away_frames.due;
    if (a > 0.0 && (p < 0.0 || a < p)) p = a;
    paced[k] = p;
  }
  double wake_at = mb_wake_slots_next(&wakes);
  if (embed_state_look_at > 0.0 && (wake_at < 0.0 || embed_state_look_at < wake_at)) wake_at = embed_state_look_at;
  if (presented_retry_at > 0.0 && (wake_at < 0.0 || presented_retry_at < wake_at)) return presented_retry_at;
  return wake_at;
}

int mb_embed_needs_frame(void) {
  if (!embed_mode || !render_ready) return 0;
  if (embed_sched.in_tick) return 1;
  int slot_live[MB_WINS];
  double paced[MB_WINS];
  double wake = embed_deadlines(slot_live, paced);
  return mb_win_embed_needs_frame(any_want_frame(), mb_now_ms(), wake, paced, slot_live, MB_WINS);
}

static void embed_sync_timer(int force_rearm) {
  if (!embed_mode || !embed_msg_hwnd || embed_sched.in_tick) return;
  int slot_live[MB_WINS];
  double paced[MB_WINS];
  double wake = embed_deadlines(slot_live, paced);
  double now = mb_now_ms();
  int any_want = any_want_frame();
  unsigned int delay_ms = 0u;
  unsigned int frame_ms = 16u;
  if (any_want && !mb_win_embed_host_pump_active(&embed_sched)) {
    frame_ms = mb_win_embed_frame_cadence_ms(display_period());
  }
  // (a closed window's resources kept till their fence maps: the tick comes back to ask it, as the window's loop does,
  // win_flight.h mb_win_grave_ask_in_ms; no frame asked for it)
  double graves_in = mb_render_graves_ask_in_ms(display_period());
  if (graves_in >= 0.0) {
    double g = now + graves_in;
    if (wake < 0.0 || g < wake) wake = g;
  }
  if (outside_cb) {
    double imports_in = mb_render_imports_ask_in_ms();
    if (imports_in >= 0.0) {
      double imp_at = now + imports_in;
      if (wake < 0.0 || imp_at < wake) wake = imp_at;
    }
  }
  // (and by the time a fence in flight reaches its limit)
  wake = mb_win_flight_wake_at(wake, mb_render_flight_limit_in_ms(), now);
  int action = mb_win_embed_plan_timer_paced(&embed_sched, any_want, now, wake, paced, slot_live,
                                             MB_WINS, force_rearm, frame_ms, &delay_ms);
  if (action > 0) SetTimer(embed_msg_hwnd, MB_EMBED_TIMER_ID, delay_ms, NULL);
  else if (action < 0) KillTimer(embed_msg_hwnd, MB_EMBED_TIMER_ID);
}

static int embed_drain_deferred_releases(void);

static mb_outside_fn win_app_get_outside_cb(void) { return outside_cb; }

static void embed_tick_internal(int from_host) {
  if (!embed_mode) return;
  // (an uncloak a root window still owes (mb_embed_set_root_cloaked) tried again, whoever drives the tick)
  embed_cloak_retry();
  if (!render_ready) return;
  if (!mb_win_embed_tick_enter(&embed_sched)) return;
  // Re-sync app_visible / per-window visibility on tick entry: showing or hiding
  // an ancestor HWND does not always send WM_SHOWWINDOW to WS_CHILD surfaces.
  tell_state();
  win_reconcile_backdrop_rects();
  // (a showing Windows was kept from, so that no position change came of it)
  for (int k = 1; k < MB_WINS; k++) embed_let_go_shown(k, 0);
  embed_drain_deferred_releases();
  // (what closed windows drew with let go of once the device is done with it: win_render.cpp mb_render_reap)
  mb_render_reap();
  // (a fence past its limit asked now: win_flight.h mb_win_flight_wake_at)
  if (mb_render_flight_limit_in_ms() == 0.0) mb_render_flight_ask_all();
  mb_capture_check_owners();
  if (mb_post_pending()) {
    told_between(MB_OUTSIDE_POSTED, 0);
  }
  if (outside_cb && mb_render_imports_untold()) {
    mb_render_imports_tell(win_app_get_outside_cb);
  }
  double now = mb_now_ms();
  // (window 0's own drawn by this tick itself)
  mb_wake_slots_due(&wakes, now, embed_wake_met, NULL);
  int any_pending_deadline = (mb_wake_slots_next(&wakes) >= 0.0) || mb_render_graves_kept();
  // (a receipt's word that could not be posted: tried again as this tick ends)
  if (embed_state_look_at > 0.0 && now >= embed_state_look_at) embed_state_look_at = 0.0;
  if (presented_retry_at > 0.0) {
    if (now >= presented_retry_at) {
      presented_retry_at = 0.0;
      presented_deferred = 1;
    } else {
      any_pending_deadline = 1;
    }
  }
  // (a held window's backoff deadline: met, its frame asked; standing, the timer kept for it)
  if (win_backoffs_tick(now, 1)) any_pending_deadline = 1;
  for (int k = 1; k < MB_WINS; k++) {
    if (!win_slot_live(&win_slots[k])) continue;
    if (win_slots[k].embed_resize_reconcile_at >= 0.0) {
      if (now >= win_slots[k].embed_resize_reconcile_at) {
        win_slots[k].embed_resize_reconcile_at = -1.0;
        mb_render_set_window_resizing(k, 0);
        if (!win_slot_away(&win_slots[k])) {
          win_slots[k].want_frame = 1;
        }
      } else {
        any_pending_deadline = 1;
      }
    }
    // (a receipt's retry, its own deadline: dropped once no ticket is asked; while its last frame was unseen, nothing
    // drawn as long as it still would not be shown (asked again a back-off on); else a frame, or once shown if away)
    if (win_slots[k].receipt_retry_at > 0.0) {
      if (now >= win_slots[k].receipt_retry_at) {
        WinSlot *rs = &win_slots[k];
        rs->receipt_retry_at = 0.0;
        int unseen = rs->receipt_occluded;
        int act = mb_receipt_retry(&rs->receipt, unseen, unseen && rs->receipt.want ? win_receipt_shown(k) : 1);
        if (act == MB_RECEIPT_RETRY_LATER) {
          rs->receipt_retry_at = now + MB_WIN_RETRY_BACKOFF_MS;
          any_pending_deadline = 1;
        } else if (act == MB_RECEIPT_RETRY_DRAW) {
          rs->receipt_occluded = 0;
          if (win_slot_away(rs)) rs->deferred_frame = 1;
          else rs->want_frame = 1;
        } else {
          rs->receipt_occluded = 0;
        }
      } else {
        any_pending_deadline = 1;
      }
    }
    if (mb_away_frame_due(&win_slots[k].away_frames, now)) win_slots[k].want_frame = 1;
    else if (win_slots[k].away_frames.due > 0.0) any_pending_deadline = 1;
    if (win_slots[k].paced_at < 0.0) continue;
    if (win_slot_away(&win_slots[k])) {
      mb_win_defer_frame_on_away(&win_slots[k].want_frame, &win_slots[k].paced_at, &win_slots[k].paced_margin,
                                 &win_slots[k].deferred_frame, 0);
    } else if (now >= win_slots[k].paced_at) {
      win_slots[k].paced_at = -1.0;
      win_slots[k].paced_margin = 0.0;
      win_slots[k].want_frame = 1;
    } else {
      any_pending_deadline = 1;
    }
  }
  // (a frame owed off the screen, its surface back on it: this round's)
  (void)embed_owed_looks(now);
  int host_deferred = (!from_host && mb_win_embed_host_pump_active(&embed_sched));
  int drew = host_deferred ? 0 : frames_round();
  // (and those this round put off)
  if (embed_owed_looks(mb_now_ms())) any_pending_deadline = 1;
  if (!drew && !host_deferred) {
    reset_all_last_begin();
  }
  mb_win_embed_tick_leave(&embed_sched);
  // (a receipt whose message could not be posted, or that came while the app's frame or the tick ran: posted now)
  if (presented_deferred) presented_post();
  // Skip redundant syscalls when completely idle & no OS timer is armed; when an OS timer
  // IS armed (including after WM_TIMER fired) or a future deadline exists, always run
  // embed_sync_timer to arm/rearm/KillTimer cleanly.
  int any_want = any_want_frame();
  int any_imports = (outside_cb != NULL && mb_render_imports_untold()) ? 1 : 0;
  if (drew || embed_sched.timer_armed || any_want || any_pending_deadline || any_imports) {
    embed_sync_timer((drew && !from_host && any_want) ? 1 : 0);
  }
}

void mb_embed_tick(void) {
  embed_tick_internal(1);
}

// The host's receipts of an embedded child's next frame presented (win.h mb_embed_request_presented): asked by
// ticket, snapshot as a frame begins (draw_frame: one asked in the frame is the next's), found presented by
// mb_host_present (that present's own result, visible, not occluded; the window not closing, its buffer not lost), told
// from a message of its own (WM_MB_PRESENTED, or a timer where it could not be posted) on the UI thread, wherever its
// message loop runs but never inside a frame or a tick (put off till they end), cleared before it is told.
static mb_embed_presented_fn presented_fn;
static uint64_t presented_seq;


MB_EMBED_RECEIPT_API void mb_embed_set_unhandled_key_handler(mb_unhandled_key_handler_fn fn, void *context) {
  embed_unhandled_key_handler_cb = fn;
  embed_unhandled_key_handler_ctx = fn ? context : NULL;
}

static int embed_import_ready(void) {
  if (!embed_mode || !embed_msg_hwnd || !outside_cb) return 0;
  if (g_embed_ui_tid != 0 && GetCurrentThreadId() != g_embed_ui_tid) return 0;
  if (win_render_suspended()) return 0;
  return mb_render_device() != NULL ? 1 : 0;
}

MB_EMBED_RECEIPT_API int32_t mb_embed_import_offer(uint32_t frame, void *nt_handle) {
  if (!embed_import_ready()) return 0;
  return mb_render_import_offer(frame, nt_handle);
}

MB_EMBED_RECEIPT_API void mb_embed_import_revoke(uint32_t frame) {
  if (!embed_mode) return;
  if (g_embed_ui_tid != 0 && GetCurrentThreadId() != g_embed_ui_tid) return;
  mb_render_import_revoke(frame);
}

int32_t mb_host_layer_import_supported(void) {
  return embed_import_ready();
}

int32_t mb_host_layer_import(int32_t frame, int32_t layer_id, int32_t pw, int32_t ph, int32_t mipmaps) {
  if (!embed_import_ready() || frame <= 0) return 0;
  int32_t req = mb_render_layer_import((uint32_t)frame, layer_id, pw, ph, mipmaps);
  if (req > 0) {
    mb_app_wake();
    embed_sync_timer(0);
  }
  return req;
}

MB_EMBED_RECEIPT_API void mb_embed_set_presented_callback(mb_embed_presented_fn fn) { presented_fn = fn; }

MB_EMBED_RECEIPT_API uint64_t mb_embed_request_presented(int32_t wid) {
  if (!embed_mode || wid <= 0 || wid >= MB_WINS) return 0;
  WinSlot *s = &win_slots[wid];
  if (!win_slot_live(s) || s->closing || !mb_receipt_win_surface(s->is_embedded_child, s->is_embedded_texture))
    return 0;
  // (one presented and not told yet is the older ticket's: replaced, never told)
  uint64_t t = mb_receipt_ask(&s->receipt, &presented_seq);
  // (a frame for it: one, the content shown as it is presented again if nothing changed, win_render.cpp
  // mb_render_present_unskipped_next; nothing more asked if that one is not presented)
  s->want_frame = 1;
  embed_schedule_wake();
  // (the embed timer set too: the wake's message may not be posted, and a static surface asks nothing else)
  if (!embed_sched.in_tick) embed_sync_timer(0);
  return t;
}

MB_EMBED_RECEIPT_API void mb_embed_cancel_presented(int32_t wid, uint64_t ticket) {
  if (wid <= 0 || wid >= MB_WINS || !ticket) return;
  WinSlot *s = &win_slots[wid];
  mb_receipt_cancel(&s->receipt, ticket);
  // (its retry withdrawn with it; the frames' own pacing left as it is)
  if (!s->receipt.want) {
    s->receipt_retry_at = 0.0;
    s->receipt_occluded = 0;
  }
}

MB_EMBED_RECEIPT_API int32_t mb_embed_set_capture_owner(int32_t wid, void *top_level_hwnd) {
  if (!embed_mode || wid <= 0 || wid >= MB_WINS) return 0;
  if (g_embed_ui_tid != 0 && GetCurrentThreadId() != g_embed_ui_tid) return 0;
  WinSlot *s = &win_slots[wid];
  if (!mb_win_capture_embed_surface_ok(win_slot_live(s), s->closing, s->is_embedded_child, s->is_embedded_texture))
    return 0;
  if (!top_level_hwnd) {
    s->capture_owner = NULL;
    s->capture_owner_tid = 0;
    mb_capture_surface_closed(wid);
    return 1;
  }
  HWND h = (HWND)top_level_hwnd;
  DWORD tid = 0;
  if (!mb_win_capture_owner_validate(h, &tid)) return 0;
  if (s->capture_owner != h || s->capture_owner_tid != tid) {
    s->capture_owner = h;
    s->capture_owner_tid = tid;
    mb_capture_surface_closed(wid);
  }
  return 1;
}

// (win.h mb_embed_clear_visual: the same surfaces mb_embed_present_now draws, at the same times; neither inside a frame
// nor a tick, where the frame in place may be its own)
MB_EMBED_RECEIPT_API int32_t mb_embed_clear_visual(int32_t wid) {
  if (!embed_mode || !render_ready || wid <= 0 || wid >= MB_WINS || frame_depth > 0 || embed_sched.in_tick ||
      win_render_suspended()) {
    return 0;
  }
  WinSlot *w = &win_slots[wid];
  if (!win_slot_live(w) || w->closing || !w->is_embedded_child) return 0;
  return mb_render_clear_visual(wid) ? 1 : 0;
}

// mb_embed_present_now_ex's frame, drawn inside the tick it entered (win_embed_sched.h mb_win_embed_sync_draw_enter):
// 1 when presented. What it tells and draws may close the window, open another in its slot or minimize it: nothing
// drawn then.
static int embed_present_now_drawn(int32_t wid) {
  uint64_t orig_gen = win_slots[wid].live_gen;
  tell_state();
  if (win_slots[wid].live_gen != orig_gen || !win_slot_live(&win_slots[wid]) || win_slots[wid].closing ||
      !win_slots[wid].h || IsIconic(win_slots[wid].h)) {
    return 0;
  }
  WinSlot *w = &win_slots[wid];
  w->want_frame = 1;
  w->deferred_frame = 0;
  w->present_now = 1;
  w->present_now_ok = 0;
  int prev_wid = win_active;
  win_use(wid);
  draw_frame();
  win_put_back(prev_wid);
  int ok = 0;
  if (win_slots[wid].live_gen == orig_gen) {
    ok = win_slots[wid].present_now_ok;
    win_slots[wid].present_now = 0;
    win_slots[wid].present_now_ok = 0;
  }
  return ok;
}

// mb_embed_present_now_ex, its waits (the device, then the compositor) over `within_ms` after it began at most, the frame
// presented all the same; 0: neither waited for; below 0: both, as long as they take.
static int embed_present_within(int32_t wid, uint32_t flags, double within_ms) {
  double from = mb_now_ms();
  if (!embed_mode || !render_ready || wid <= 0 || wid >= MB_WINS || win_render_suspended()) return 0;
  WinSlot *w = &win_slots[wid];
  if (!win_slot_live(w) || w->closing || !w->is_embedded_child || !w->h || IsIconic(w->h)) return 0;
  // (never inside a tick, a frame or a draw; a tick of its own: a WM_SIZE its frame sends back (an embedder sizing its
  // child from the app's frame or what it is told first) draws nothing inside it, its want_frame drawn by the timer
  // armed as it ends)
  if (!mb_win_embed_sync_draw_enter(&embed_sched, draw_depth, frame_depth)) return 0;
  // (sized to its parent first where asked (embed_flags.h): inside the tick, so the WM_SIZE that sends draws nothing,
  // the frame below drawn at the new size; nothing shown, hidden or activated)
  // (the surface as it was asked: what its WM_SIZE tells may close it or open another in its slot)
  HWND h = w->h;
  uint64_t gen = w->live_gen;
  int sized = 1, want_w = 0, want_h = 0;
  if (mb_embed_present_flags_sanitize(flags) & MB_EMBED_PRESENT_SYNC_PARENT) {
    // (a parent whose size cannot be read: nothing drawn, rather than a frame at a size not asked; one of no size
    // leaves the surface as it is, embed_flags.h)
    HWND parent = GetParent(h);
    RECT prc;
    if (!parent || !GetClientRect(parent, &prc)) {
      sized = 0;
    } else if (mb_embed_present_syncs_parent(flags, (double)prc.right, (double)prc.bottom)) {
      want_w = prc.right;
      want_h = prc.bottom;
      sized = SetWindowPos(h, NULL, 0, 0, want_w, want_h, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW) != 0;
    }
  }
  RECT rc;
  int ok = 0;
  if (sized && win_slot_live(w) && !w->closing && w->h == h && w->live_gen == gen && GetClientRect(h, &rc) &&
      rc.right > 0 && rc.bottom > 0 && (!want_w || (rc.right == want_w && rc.bottom == want_h))) {
    ok = embed_present_now_drawn(wid);
  }
  mb_win_embed_tick_leave(&embed_sched);
  if (ok) {
    // (its GPU work done and its composition committed with its Present either way; the compositor's next composition
    // waited for only where asked: embed_flags.h)
    if (within_ms < 0.0) {
      mb_render_finish();
      if (mb_embed_present_waits_compositor(flags)) (void)DwmFlush();
    } else if (within_ms > 0.0) {
      // (the compositor's next composition cannot be waited for a while only: not begun without the time for it)
      double left = from + within_ms - mb_now_ms();
      if (left > 0.0 && mb_render_finish_within(left) && mb_embed_present_waits_compositor(flags) &&
          from + within_ms - mb_now_ms() >= display_period())
        (void)DwmFlush();
    }
  }
  // (a receipt that came while it drew, and a frame asked meanwhile (deferred by the tick, never posted): as a tick's
  // end has them)
  if (presented_deferred) presented_post();
  embed_sync_timer(0);
  return ok ? 1 : 0;
}

MB_EMBED_RECEIPT_API int32_t mb_embed_present_now_ex(int32_t wid, uint32_t flags) {
  return embed_present_within(wid, flags, -1.0);
}

// (win.h: mb_embed_present_now_ex with no flags, the compositor's next composition waited for)
MB_EMBED_RECEIPT_API int32_t mb_embed_present_now(int32_t wid) { return mb_embed_present_now_ex(wid, 0); }

// (win.h mb_embed_set_bounds: the child window placed, as it was otherwise; its WM_SIZE, sent back inside, draws
// nothing inside a frame, a draw or a tick (win_size_sync, the WM_SIZE's own sync draw), nor while it is hidden)
MB_EMBED_RECEIPT_API int32_t mb_embed_set_bounds(int32_t wid, int32_t x, int32_t y, int32_t w, int32_t h) {
  if (!embed_mode || wid <= 0 || wid >= MB_WINS || !mb_embed_bounds_ok(w, h)) return 0;
  WinSlot *s = &win_slots[wid];
  if (!win_slot_live(s) || s->closing || !s->is_embedded_child || s->is_embedded_texture || !s->h) return 0;
  return SetWindowPos(s->h, NULL, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW) ? 1 : 0;
}

MB_EMBED_RECEIPT_API int32_t mb_embed_set_root_cloaked(int32_t wid, int32_t cloaked) {
  if (!embed_mode || wid <= 0 || wid >= MB_WINS) return 0;
  WinSlot *s = &win_slots[wid];
  if (!win_slot_live(s) || s->closing || !s->is_embedded_child || s->is_embedded_texture || !s->h) return 0;
  HWND root = NULL;
  if (cloaked) {
    root = GetAncestor(s->h, GA_ROOT);
    if (!root || root == s->h) return 0;
  }
  int ok = mb_embed_root_cloak_set(&embed_cloak_book, wid, (uintptr_t)root, cloaked != 0, embed_cloak_call, NULL);
  embed_cloak_timer();
  return ok ? 1 : 0;
}

static int presented_post_message(void *ctx) {
  (void)ctx;
  return PostMessageW(embed_msg_hwnd, WM_MB_PRESENTED, 0, 0) != 0;
}
static int presented_post_timer(void *ctx) {
  (void)ctx;
  return SetTimer(embed_msg_hwnd, MB_PRESENTED_TIMER_ID, USER_TIMER_MINIMUM, NULL) != 0;
}

static void presented_post(void) {
  presented_deferred = 0;
  if (presented_posted || !embed_mode || !embed_msg_hwnd) return;
  int any = 0;
  for (int k = 1; k < MB_WINS && !any; k++) any = win_slots[k].receipt.due != 0;
  if (!any) return;
  // (not posted, the message queue full: a timer of the window's, which takes no place in the queue (WM_TIMER is made
  // as the queue is read); that failing too, tried again as the next frame or tick ends)
  if (mb_receipt_post(presented_post_message, presented_post_timer, NULL)) {
    presented_posted = 1;
    presented_retry_at = 0.0;
  } else {
    presented_deferred = 1;
    // (a static surface asks no frame or tick of its own: the embed timer brings one a back-off on)
    presented_retry_at = mb_now_ms() + MB_WIN_RETRY_BACKOFF_MS;
    if (!embed_sched.in_tick) embed_sync_timer(0);
  }
}

static void presented_tell(void) {
  presented_posted = 0;
  // (dispatched by a loop run inside a frame or a tick: told once it ends, the frame's end or the tick's posting again)
  if (frame_depth > 0 || embed_sched.in_tick) {
    presented_deferred = 1;
    return;
  }
  for (int k = 1; k < MB_WINS; k++) {
    WinSlot *s = &win_slots[k];
    uint64_t t = mb_receipt_take(&s->receipt);
    if (!t) continue;
    if (!win_slot_live(s) || s->closing || !mb_receipt_win_surface(s->is_embedded_child, s->is_embedded_texture))
      continue;
    mb_embed_presented_fn fn = presented_fn;
    if (fn) fn((int32_t)k, t);
  }
}

// ---- a surface made ready to be shown (win.h mb_embed_prepare_show, embed_prepare.h) ----
//
// Looked at by a timer of the embed message window while any is, and as a page has drawn (mb_app_prepared_look). Each
// look: its own frame drawn (never waited for), its pages', then its own once more over them, that one done on the
// device and a composition past: ready. Nothing of it runs inside a frame or a tick; the next look has it.

static mb_embed_prepared_fn prepared_fn;
static uint64_t prepare_seq;
static MbPrepareWords prepare_words;
static int prepare_timer_set, prepare_posted, prepare_looking;

static void prepare_timer_sync(void) {
  int busy = prepare_words.n > 0;
  for (int k = 1; k < MB_WINS && !busy; k++) busy = win_slots[k].prepare.phase != MB_PREPARE_NONE;
  if (!embed_msg_hwnd) return;
  if (busy && !prepare_timer_set) {
    prepare_timer_set = SetTimer(embed_msg_hwnd, MB_PREPARE_TIMER_ID, MB_PREPARE_POLL_MS, NULL) != 0;
  } else if (!busy && prepare_timer_set) {
    KillTimer(embed_msg_hwnd, MB_PREPARE_TIMER_ID);
    prepare_timer_set = 0;
  }
}
void mb_app_prepared_look(void) {
  if (embed_mode && embed_msg_hwnd && !prepare_posted) prepare_posted = PostMessageW(embed_msg_hwnd, WM_MB_PREPARE, 0, 0) != 0;
}

// The surface's own frame, drawn out of sight, its pages drawn before it or not.
static void prepare_draw(int wid, int pages) {
  WinSlot *s = &win_slots[wid];
  uint64_t gen = s->live_gen, ticket = s->prepare.ticket;
  int ok = embed_present_within(wid, MB_EMBED_PRESENT_NO_DWM_FLUSH, 0.0);
  // (only where the surface, and what was asked of it, is still what it was)
  if (s->live_gen == gen && s->prepare.ticket == ticket) mb_prepare_drew(&s->prepare_draws, pages, ok, mb_now_ms());
}

static void prepare_step(int wid, int shown, double now) {
  WinSlot *s = &win_slots[wid];
  int asked = s->prepare.phase == MB_PREPARE_ASKED;
  if (shown) {
    // (shown before it was ready: its frames are the loop's own, its pages' still waited for)
    if (asked && mb_views_prepared(wid) && mb_render_drawn_through(wid)) mb_prepare_ready(&s->prepare, &prepare_words, wid, now);
    return;
  }
  // (its pages asked to draw only once it has a frame of its own, which is where they are placed)
  int pages = asked && s->prepare_draws.drawn && mb_views_prepared(wid);
  switch (mb_prepare_next(&s->prepare_draws, asked, pages, s->want_frame || s->deferred_frame,
                          mb_render_drawn_through(wid), display_period(), now)) {
    case MB_PREPARE_DRAW: prepare_draw(wid, pages); break;
    case MB_PREPARE_DONE: mb_prepare_ready(&s->prepare, &prepare_words, wid, now); break;
    default: break;
  }
}

static void prepare_tell(void) {
  MbPrepareWord w;
  // (those owed now: one its word asks for anew is the next look's)
  for (int left = prepare_words.n; left > 0 && mb_prepare_take(&prepare_words, &w); left--) {
    mb_embed_prepared_fn fn = prepared_fn;
    if (fn) fn(w.wid, w.ticket, w.how);
  }
}

static void prepare_look(void) {
  prepare_posted = 0;
  if (!embed_mode || prepare_looking || frame_depth > 0 || draw_depth > 0 || embed_sched.in_tick) return;
  prepare_looking = 1;
  int any = 0;
  for (int k = 1; k < MB_WINS && !any; k++) any = win_slots[k].prepare.phase != MB_PREPARE_NONE;
  if (any) tell_state();
  for (int k = 1; k < MB_WINS && any; k++) {
    WinSlot *s = &win_slots[k];
    if (s->prepare.phase == MB_PREPARE_NONE) continue;
    if (!win_slot_live(s) || s->closing) {
      prepare_gone(k);
      continue;
    }
    double now = mb_now_ms();
    int shown = !win_slot_away(s);
    if (mb_prepare_look(&s->prepare, &prepare_words, k, shown, now)) mb_views_prepare(k, 0);
    else prepare_step(k, shown, now);
  }
  prepare_looking = 0;
  prepare_tell();
  prepare_timer_sync();
}

// Surface `wid` closing, or gone.
static void prepare_gone(int wid) {
  if (win_slots[wid].prepare.phase == MB_PREPARE_NONE) return;
  mb_prepare_stop(&win_slots[wid].prepare, &prepare_words, wid, MB_EMBED_PREPARED_DETACHED);
  mb_views_prepare(wid, 0);
  mb_app_prepared_look();
}
// The embed message window gone, the embedding with it: nobody left to tell.
static void prepare_drop_all(void) {
  if (prepare_timer_set) KillTimer(embed_msg_hwnd, MB_PREPARE_TIMER_ID);
  prepare_timer_set = prepare_posted = 0;
  prepare_words.n = 0;
  for (int k = 1; k < MB_WINS; k++) mb_prepare_end(&win_slots[k].prepare);
}

MB_EMBED_RECEIPT_API void mb_embed_set_prepared_callback(mb_embed_prepared_fn fn) { prepared_fn = fn; }

MB_EMBED_RECEIPT_API uint64_t mb_embed_prepare_show(int32_t wid) {
  if (!embed_mode || !embed_msg_hwnd || wid <= 0 || wid >= MB_WINS) return 0;
  if (g_embed_ui_tid != 0 && GetCurrentThreadId() != g_embed_ui_tid) return 0;
  WinSlot *s = &win_slots[wid];
  if (!win_slot_live(s) || s->closing || !s->is_embedded_child || s->is_embedded_texture) return 0;
  uint64_t before = s->prepare.ticket;
  uint64_t t = mb_prepare_ask(&s->prepare, &prepare_words, MB_WINS, &prepare_seq, mb_now_ms());
  if (!t || t == before) return t;
  memset(&s->prepare_draws, 0, sizeof s->prepare_draws);
  prepare_timer_sync();
  mb_app_prepared_look();
  mb_views_prepare(wid, 1);
  return t;
}

MB_EMBED_RECEIPT_API void mb_embed_cancel_prepare(int32_t wid, uint64_t ticket) {
  if (!embed_mode || wid <= 0 || wid >= MB_WINS) return;
  if (g_embed_ui_tid != 0 && GetCurrentThreadId() != g_embed_ui_tid) return;
  if (!mb_prepare_cancel(&win_slots[wid].prepare, &prepare_words, wid, ticket)) return;
  mb_views_prepare(wid, 0);
  mb_app_prepared_look();
}

// Surface `wid` about to be shown by Windows, by itself (its WM_SHOWWINDOW): its frame drawn and committed first, and
// the window held to a point of itself till the compositor has it. What is committed to a window's visual is composed
// with it only from the composition after the one it is first shown in: what is seen in that one is the child window's
// own surface, which nothing paints (white). So it is let go of (embed_let_go_shown) one composition after it is shown,
// and at once then: what is changed soon after a composition begins is all in the next one, but for some 1 show in 2000
// (measured: the ground seen for a composition all the same; waiting longer first made it no rarer, letting go later more often).
static void embed_hold_shown(WinSlot *s) {
  if (s->show_held) return;
  HRGN had = CreateRectRgn(0, 0, 0, 0), point = CreateRectRgn(0, 0, 1, 1);
  if (had && GetWindowRgn(s->h, had) == ERROR) {
    DeleteObject(had);
    had = NULL;
  }
  // (the system's own once it is taken; its position change, sent back inside, is before it counts as held. What hears
  // that may close the surface)
  uint64_t gen = s->live_gen;
  int took = point && SetWindowRgn(s->h, point, FALSE);
  if (!took && point) DeleteObject(point);
  if (!took || s->live_gen != gen) {
    if (had) DeleteObject(had);
    return;
  }
  s->show_held = 1;
  s->show_rgn = had;
}
// Let go of, whatever became of the showing; `composed`: a composition waited for first, the window shown. 1 where it
// was held.
static int embed_let_go_shown(int wid, int composed) {
  if (wid < 0 || !win_slots[wid].show_held) return 0;
  WinSlot *s = &win_slots[wid];
  HRGN had = s->show_rgn;
  s->show_held = 0;
  s->show_rgn = NULL;
  if (composed) (void)DwmFlush();
  if (!SetWindowRgn(s->h, had, FALSE) && had) DeleteObject(had);
  return 1;
}
static void embed_draw_as_shown(int wid) {
  WinSlot *s = &win_slots[wid];
  if (!embed_mode || win_making >= 0 || !win_slot_live(s) || s->closing || !s->is_embedded_child || !s->h ||
      IsWindowVisible(s->h)) {
    return;
  }
  HWND parent = GetParent(s->h);
  if (!parent || !IsWindowVisible(parent) || win_hwnd_minimized(s->h) || win_render_suspended()) return;
  uint64_t gen = s->live_gen;
  s->showing = 1;
  int drawn = embed_present_within(wid, MB_EMBED_PRESENT_NO_DWM_FLUSH, MB_SHOW_WAIT_MS);
  if (s->live_gen != gen) return;
  s->showing = 0;
  if (drawn) embed_hold_shown(s);
  if (s->live_gen == gen) s->show_drawn = 1;
}

void mb_embed_set_host_pump(int active) {
  int was = mb_win_embed_host_pump_active(&embed_sched);
  mb_win_embed_set_host_pump(&embed_sched, active);
  if (!embed_mode || !embed_msg_hwnd || embed_sched.in_tick) return;
  if (was != mb_win_embed_host_pump_active(&embed_sched)) {
    embed_sync_timer(0);
  }
}

// (embed_flags.h answers WM_MOUSEACTIVATE / WM_POINTERACTIVATE with winuser.h's values)
typedef char mb_embed_ma_noactivate_is_winuser[(MB_EMBED_MA_NOACTIVATE == MA_NOACTIVATE) ? 1 : -1];
typedef char mb_win_pa_noactivate_is_winuser[(MB_WIN_PA_NOACTIVATE == PA_NOACTIVATE) ? 1 : -1];

int32_t mb_embed_attach(void *parent_hwnd, int32_t clear_bg) {
  return mb_embed_attach_ex(parent_hwnd, clear_bg, 0);
}

int32_t mb_embed_attach_ex(void *parent_hwnd, int32_t clear_bg, int32_t flags) {
  if (!embed_mode || !render_ready || !*win_class || !embed_msg_hwnd) return -1;
  int wid = 0;
  for (int k = 1; k < MB_WINS; k++) {
    if (mb_win_slot_can_open(win_slot_live(&win_slots[k]), win_slots[k].close_tell_pending)) {
      wid = k;
      break;
    }
  }
  if (!wid) return -1;

  HWND parent = (HWND)parent_hwnd;
  RECT rc = {0, 0, 240, 600};
  if (parent && GetClientRect(parent, &rc) && (rc.right - rc.left) > 0 && (rc.bottom - rc.top) > 0) {
    // use parent's client size
  } else {
    rc.left = 0; rc.top = 0; rc.right = 240; rc.bottom = 600;
  }

  WinSlot *w = &win_slots[wid];
  win_slot_fresh(w);
  w->is_embedded_child = 1;
  // (before the child is made: the messages it is sent as it is made, WM_NCHITTEST's among them, already see them)
  w->embed_flags = mb_embed_flags_sanitize(flags);
  w->clear = clear_bg != 0;
  w->inset = 0;
  w->attached_pw = rc.right - rc.left;
  w->attached_ph = rc.bottom - rc.top;

  // WS_EX_NOREDIRECTIONBITMAP is for top-level windows; keep ex=0 for WS_CHILD
  // so CreateWindowExW succeeds on both DComp desktops and headless WARP CI.
  DWORD ex = 0;
  DWORD st = WS_CHILD | WS_CLIPSIBLINGS | WS_CLIPCHILDREN | (parent ? WS_VISIBLE : 0);
  HWND actual_parent = parent ? parent : embed_msg_hwnd;

  win_making = wid;
  HWND h = CreateWindowExW(ex, win_class, L"", st, 0, 0, rc.right - rc.left, rc.bottom - rc.top,
                           actual_parent, NULL, GetModuleHandleW(NULL), NULL);
  win_making = -1;
  if (!h) {
    win_slot_fresh(w);
    return -1;
  }
  w->h = h;
  w->scale = win_scale(h);
  if (w->scale <= 0.0) w->scale = 1.0;
  ImmAssociateContextEx(h, NULL, 0);
  if (!mb_render_open_ex(wid, h, clear_bg)) {
    win_slot_fresh(w);
    DestroyWindow(h);
    return -1;
  }
  if (clear_bg) mb_render_set_clear(wid, 1);
  embed_sync_host_window_hooks();
  uint64_t attached_gen = w->live_gen;
  w->want_frame = 1;
  embed_schedule_wake();
  tell_state();
  if (win_slots[wid].live_gen != attached_gen || win_slots[wid].h != h) {
    return -1;
  }
  return wid;
}

void mb_embed_set_flags(int32_t wid, int32_t flags) {
  if (!embed_mode || wid <= 0 || wid >= MB_WINS || !win_slot_live(&win_slots[wid])) return;
  WinSlot *w = &win_slots[wid];
  if (!w->is_embedded_child || w->closing) return;
  flags = mb_embed_flags_sanitize(flags);
  int before = w->embed_flags;
  if (flags == before) return;
  w->embed_flags = flags;
  if (!w->h) return;  // (a texture surface: its input the host's to inject, nothing of a window's to change)
  HWND saved_h = w->h;
  uint64_t saved_gen = w->live_gen;
  // Non-activating turned on while the child, or a window in it (a web view's), has the focus: its root window given
  // it (the host's to give it to what it wants), so that a surface that should not hold the keys never keeps them. Off
  // again, nothing is taken back.
  HWND focus = GetFocus();
  if (mb_embed_should_resign_focus(before, flags) && focus && (focus == w->h || IsChild(w->h, focus))) {
    HWND root = GetAncestor(w->h, GA_ROOT);
    SetFocus(root && root != w->h ? root : NULL);
    // (the focus moved told at once, WM_KILLFOCUS: the app may have closed the surface meanwhile)
    if (!win_slot_live(w) || w->h != saved_h || w->live_gen != saved_gen || !w->is_embedded_child) return;
  }
  // Click-through turned on: no press reaches the surface any more, so whatever of one it holds is dropped now, never
  // let go later (an up without its down): its web views told the pointer left and their capture let go, a press of
  // the canvas cancelled for the app (its up swallowed whenever it comes) and its capture let go, then the canvas told
  // the pointer left. The slot's own state is all settled first: what the app is told after (each on the UI thread,
  // at once) may close the surface or open another in its number, and nothing is told past that.
  MbEmbedPointerDrop d = mb_embed_click_through_drop(before, flags, w->mouse_captured_mask, w->right_down);
  if (!d.views) return;
  int prev = win_active;
  int hovered = w->canvas_hovered;
  int leave = mb_win_route_on_canvas_mouse_leave(&hovered, 0, 0);
  int views_held = mb_views_clear_pointer(wid);
  mb_embed_suppress_after_drop(&w->embed_up_suppress, d, views_held);
  w->mouse_captured_mask = 0;
  w->right_down = 0;
  w->canvas_hovered = 0;
  if (d.release && GetCapture() == saved_h) ReleaseCapture();
  int told[4] = {d.primary, d.middle, d.secondary, leave};
  for (int k = 0; k < 4; k++) {
    if (!told[k]) continue;
    WinSlot *s = &win_slots[wid];
    if (!win_slot_live(s) || s->h != saved_h || s->live_gen != saved_gen || !s->is_embedded_child) break;
    win_use(wid);
    if (k == 0) pointer_by(0, 3, -1, -1, 0);
    else if (k == 1) pointer_by(0, 3, -1, -1, 3);
    else if (k == 2) pointer_by(0, 3, -1, -1, 2);
    else pointer_by(0, 7, -1, -1, 0);
  }
  win_put_back(prev);
}

void mb_embed_detach(int32_t wid) {
  if (!embed_mode || wid <= 0 || wid >= MB_WINS || !win_slot_live(&win_slots[wid])) return;
  WinSlot *w = &win_slots[wid];
  HWND h = w->h;
  // (marked first: however the slot closes from here, by win_closed below or by the host destroying the child from
  // what this sends it, the host is not told of a close it asked for; win_closed's win_slot_fresh clears it)
  w->embed_detaching = 1;
  // The mouse capture the surface (or a window in it) still holds let go of while its slot is live, before it is
  // destroyed: a child the host parked under HWND_MESSAGE is destroyed without WM_CAPTURECHANGED, and the capture
  // would outlive it. Its pressed buttons cleared first: the app (its tree already gone) told nothing, so the
  // WM_CAPTURECHANGED this sends at once only undoes what is the library's own (the web views' capture, hit rects).
  HWND cap = h ? GetCapture() : NULL;
  if (cap && (cap == h || IsChild(h, cap))) {
    uint64_t gen = w->live_gen;
    w->mouse_captured_mask = 0;
    w->right_down = 0;
    ReleaseCapture();
    // (the host's own subclass sees it first and may destroy the child in it, or the slot be given away meanwhile:
    // then it is closed already, and not this one's to close)
    if (!win_slot_live(w) || w->h != h || w->live_gen != gen) return;
  }
  win_closed(wid);
  if (h) DestroyWindow(h);
}

int32_t mb_embed_attach_texture(int32_t pw, int32_t ph, double scale, int32_t clear_bg) {
  if (!embed_mode || !render_ready || !embed_msg_hwnd) return -1;
  int wid = 0;
  for (int k = 1; k < MB_WINS; k++) {
    if (mb_win_slot_can_open(win_slot_live(&win_slots[k]), win_slots[k].close_tell_pending)) {
      wid = k;
      break;
    }
  }
  if (!wid) return -1;
  if (pw <= 0) pw = 1;
  if (ph <= 0) ph = 1;
  if (scale <= 0.0) scale = 1.0;

  WinSlot *w = &win_slots[wid];
  win_slot_fresh(w);
  w->is_embedded_child = 1;
  w->is_embedded_texture = 1;
  w->clear = clear_bg != 0;
  w->inset = 0;
  w->scale = scale;
  w->ext_pw = pw;
  w->ext_ph = ph;
  w->attached_pw = pw;
  w->attached_ph = ph;
  w->ext_visible = 1;
  if (!mb_render_open_texture(wid, pw, ph, clear_bg)) {
    win_slot_fresh(w);
    return -1;
  }
  uint64_t attached_gen = w->live_gen;
  w->want_frame = 1;
  embed_schedule_wake();
  tell_state();
  if (win_slots[wid].live_gen != attached_gen || !win_slots[wid].is_embedded_texture) {
    return -1;
  }
  return wid;
}

void mb_embed_resize_texture(int32_t wid, int32_t pw, int32_t ph, double scale) {
  if (!embed_mode || wid <= 0 || wid >= MB_WINS || !win_slots[wid].is_embedded_texture) return;
  WinSlot *w = &win_slots[wid];
  if (pw < 0) pw = 0;
  if (ph < 0) ph = 0;
  if (scale <= 0.0) scale = w->scale > 0.0 ? w->scale : 1.0;
  int changed = (w->ext_pw != pw || w->ext_ph != ph || w->scale != scale);
  w->ext_pw = pw;
  w->ext_ph = ph;
  w->scale = scale;
  if (changed && w->ext_visible && pw > 0 && ph > 0) {
    w->want_frame = 1;
    embed_schedule_wake();
  }
}

static int win_input_target_current(const WinSlot *w, uint64_t gen) {
  return ws == w && w->live_gen == gen && win_slot_live(w);
}

static void win_embed_release_input(int wid, int lost_focus) {
  WinSlot *w = &win_slots[wid];
  uint64_t gen = w->live_gen;
  int32_t codes[32];
  int reset_space = lost_focus || w->held_key_count || mb_non_mod_keys_count(&w->phys_non_mod_keys);
  int had_preedit = w->marked_len > 0;
  int n = win_held_drain(w, codes);

  // A guest callback can detach the target and reuse its slot.
  if (had_preedit) {
    w->marked_len = 0;
    send_text(1, L"", 0, 0, 0);
    if (!win_input_target_current(w, gen)) return;
  }
  if (reset_space && outside_cb) {
    outside_cb(MB_OUTSIDE_SPACE, 0, 0);
    if (!win_input_target_current(w, gen)) return;
  }
  for (int i = 0; i < n && outside_cb; i++) {
    outside_cb(MB_OUTSIDE_KEY_UP, codes[i], 0);
    if (!win_input_target_current(w, gen)) return;
  }
  if (lost_focus) mb_cb.key(wid, 0, 0);
}

void mb_embed_set_texture_visible(int32_t wid, int32_t visible) {
  if (!embed_mode || wid <= 0 || wid >= MB_WINS || !win_slots[wid].is_embedded_texture) return;
  WinSlot *w = &win_slots[wid];
  int next = visible != 0;
  if (w->ext_visible == next) return;
  w->ext_visible = next;
  if (!next) {
    int lost_focus = w->ext_focused;
    w->ext_focused = 0;
    if (render_ready) {
      int back = win_active;
      win_use(wid);
      win_embed_release_input(wid, lost_focus);
      win_put_back(back);
    }
  }
  tell_state();
  if (next && w->ext_pw > 0 && w->ext_ph > 0) {
    w->want_frame = 1;
    embed_schedule_wake();
  }
}

void mb_embed_set_texture_ready_callback(mb_embed_tex_ready_fn fn) {
  if (mb_render_set_texture_ready_callback(fn) && embed_mode) {
    int woke = 0;
    for (int k = 1; k < MB_WINS; k++) {
      if (win_slots[k].is_embedded_texture && win_slots[k].ext_visible &&
          win_slots[k].ext_pw > 0 && win_slots[k].ext_ph > 0) {
        win_slots[k].want_frame = 1;
        woke = 1;
      }
    }
    if (woke) embed_schedule_wake();
  }
}

typedef struct {
  int32_t wid;
  int32_t slot_idx;
  uint64_t gen;
  uint64_t frame_serial;
} EmbedTexReleaseReq;

#define EMBED_REL_Q_CAP 256
static SRWLOCK g_embed_rel_lock = SRWLOCK_INIT;
static EmbedTexReleaseReq g_embed_rel_q[EMBED_REL_Q_CAP];
static int g_embed_rel_head = 0;
static int g_embed_rel_count = 0;

static int embed_release_slot_impl(int32_t wid, int32_t slot_idx, uint64_t gen, uint64_t frame_serial, int post_wake) {
  if (mb_render_release_texture_slot(wid, slot_idx, gen, frame_serial) &&
      embed_mode && wid > 0 && wid < MB_WINS &&
      win_slots[wid].is_embedded_texture && win_slots[wid].ext_visible) {
    win_slots[wid].want_frame = 1;
    if (post_wake) embed_schedule_wake();
    return 1;
  }
  return 0;
}

static int embed_drain_deferred_releases(void) {
  EmbedTexReleaseReq batch[EMBED_REL_Q_CAP];
  int n = 0;
  AcquireSRWLockExclusive(&g_embed_rel_lock);
  while (g_embed_rel_count > 0 && n < EMBED_REL_Q_CAP) {
    batch[n++] = g_embed_rel_q[g_embed_rel_head];
    g_embed_rel_head = (g_embed_rel_head + 1) % EMBED_REL_Q_CAP;
    g_embed_rel_count--;
  }
  ReleaseSRWLockExclusive(&g_embed_rel_lock);
  int unblocked = 0;
  for (int i = 0; i < n; i++) {
    if (embed_release_slot_impl(batch[i].wid, batch[i].slot_idx, batch[i].gen, batch[i].frame_serial, 0)) {
      unblocked = 1;
    }
  }
  return unblocked;
}

int32_t mb_embed_release_texture_slot(int32_t wid, int32_t slot_idx, uint64_t gen, uint64_t frame_serial) {
  if (g_embed_ui_tid != 0 && GetCurrentThreadId() != g_embed_ui_tid) {
    if (!embed_msg_hwnd) return 0;
    AcquireSRWLockExclusive(&g_embed_rel_lock);
    if (g_embed_rel_count >= EMBED_REL_Q_CAP) {
      ReleaseSRWLockExclusive(&g_embed_rel_lock);
      return 0;
    }
    int tail = (g_embed_rel_head + g_embed_rel_count) % EMBED_REL_Q_CAP;
    g_embed_rel_q[tail].wid = wid;
    g_embed_rel_q[tail].slot_idx = slot_idx;
    g_embed_rel_q[tail].gen = gen;
    g_embed_rel_q[tail].frame_serial = frame_serial;
    g_embed_rel_count++;
    if (InterlockedCompareExchange(&embed_rel_wake_posted, 1, 0) == 0) {
      if (!PostMessageW(embed_msg_hwnd, WM_APP, 2, 0)) {
        g_embed_rel_count--;
        InterlockedExchange(&embed_rel_wake_posted, 0);
        ReleaseSRWLockExclusive(&g_embed_rel_lock);
        return 0;
      }
    }
    ReleaseSRWLockExclusive(&g_embed_rel_lock);
    return 1;
  }
  (void)embed_release_slot_impl(wid, slot_idx, gen, frame_serial, 1);
  return 1;
}

void mb_embed_inject_pointer(int32_t wid, int32_t kind, double x, double y, int32_t button) {
  if (!embed_mode || !render_ready || wid <= 0 || wid >= MB_WINS || !win_slot_live(&win_slots[wid])) return;
  int back = win_active;
  win_use(wid);
  pointer_by(0, kind, x, y, button);
  win_put_back(back);
}

void mb_embed_inject_wheel(int32_t wid, double x, double y, double dx, double dy, int32_t mods) {
  if (!embed_mode || !render_ready || wid <= 0 || wid >= MB_WINS || !win_slot_live(&win_slots[wid])) return;
  int back = win_active;
  win_use(wid);
  mb_cb.wheel(wid, x, y, dx, dy, mods);
  win_put_back(back);
}

void mb_embed_inject_key(int32_t wid, int32_t code, int32_t mods, int32_t is_up) {
  if (!embed_mode || !render_ready || wid <= 0 || wid >= MB_WINS || !win_slot_live(&win_slots[wid])) return;
  int back = win_active;
  win_use(wid);
  if (is_up) {
    if (win_held_take_code(code) && outside_cb) {
      outside_cb(MB_OUTSIDE_KEY_UP, code, mods);
    }
  } else {
    if (code != 0) win_held_record((uint16_t)(0x8000u | ((uint32_t)code & 0x7FFFu)), code);
    mb_cb.key(wid, code, mods);
  }
  win_put_back(back);
}

MB_EMBED_RECEIPT_API int32_t mb_embed_inject_vk(int32_t wid, uint32_t vk, uint32_t lparam, int32_t is_up) {
  if (!mb_win_embed_vk_valid(vk)) return 0;
  if (!embed_mode || !render_ready || wid <= 0 || wid >= MB_WINS || !win_slot_live(&win_slots[wid])) return 0;
  int back = win_active;
  win_use(wid);
  int is_sys = mb_win_embed_sys_key(vk, lparam, GetKeyState(VK_CONTROL) < 0);
  int consumed = is_up ? win_dispatch_vk_up(vk, (LPARAM)lparam, is_sys)
                       : win_dispatch_vk_down(ws->h, vk, (LPARAM)lparam, is_sys);
  win_put_back(back);
  return consumed;
}

void mb_embed_inject_text(int32_t wid,
                          int32_t kind,
                          const uint16_t *utf16,
                          int32_t len,
                          int32_t sel_start,
                          int32_t sel_len) {
  if (!embed_mode || !render_ready || wid <= 0 || wid >= MB_WINS || !win_slot_live(&win_slots[wid])) return;
  if (len < 0 || (len > 0 && !utf16)) return;
  int back = win_active;
  win_use(wid);
  if (kind == 1) {
    ws->marked_len = len;
  } else if (kind == 0 || kind == 2) {
    ws->marked_len = 0;
  }
  send_text(kind, (const WCHAR *)(utf16 ? utf16 : (const uint16_t *)L""), len, sel_start, sel_len);
  win_put_back(back);
}

void mb_embed_inject_focus(int32_t wid, int32_t focused) {
  if (!embed_mode || !render_ready || wid <= 0 || wid >= MB_WINS || !win_slot_live(&win_slots[wid])) return;
  int back = win_active;
  win_use(wid);
  int next_focus = focused != 0;
  int focus_changed = (ws->ext_focused != next_focus);
  ws->ext_focused = next_focus;
  if (focused) {
    mb_cb.key(wid, 0, mods_told());
  } else {
    win_embed_release_input(wid, 1);
  }
  if (focus_changed) tell_state();
  win_put_back(back);
}

int32_t mb_embed_get_ime_state(int32_t wid,
                               int32_t *out_active,
                               double *out_x,
                               double *out_y,
                               double *out_w,
                               double *out_h) {
  if (wid <= 0 || wid >= MB_WINS || !win_slot_live(&win_slots[wid])) {
    if (out_active) *out_active = 0;
    return 0;
  }
  const WinSlot *w = &win_slots[wid];
  if (out_active) *out_active = w->ime_active ? 1 : 0;
  if (out_x) *out_x = w->caret[0];
  if (out_y) *out_y = w->caret[1];
  if (out_w) *out_w = w->caret[2];
  if (out_h) *out_h = w->caret[3];
  return 1;
}

MB_EMBED_RECEIPT_API int32_t mb_embed_get_ime_action(int32_t wid) {
  if (wid <= 0 || wid >= MB_WINS || !win_slot_live(&win_slots[wid])) return 0;
  return win_slots[wid].ime_action;
}

int32_t mb_embed_get_cursor(int32_t wid) {
  if (wid <= 0 || wid >= MB_WINS || !win_slot_live(&win_slots[wid])) return 0;
  return win_slots[wid].cursor_kind;
}

void *mb_embed_view(int32_t wid) {
  if (wid <= 0 || wid >= MB_WINS) return NULL;
  return (void *)win_slots[wid].h;
}

void *mb_embed_container(int32_t wid) {
  return mb_embed_view(wid);
}

// immediate wake entry point for ui::wake_now()
void mb_host_wake_now(void) { mb_app_wake(); }

// A message posted from outside the frames (post.h), on whatever thread: the app told on the window's thread
// (told_between), which takes what changes only signals (a remote screen's frame) without a frame.
static void mb_post_wake(void) { post_app(WM_MB_POSTED, 0, 0); }

int mb_win_notice_claim(void) { return mb_notice_claim(); }

void mb_app_streamed(int id) { post_app(WM_MB_STREAMED, (WPARAM)id, 0); }
static void mb_app_picked(void) { post_app(WM_MB_PICKED, 0, 0); }
void mb_app_told(int kind, int id) { post_app(WM_MB_TOLD, (WPARAM)kind, (LPARAM)id); }

int mb_app_call(void (*fn)(void *), void *arg) { return post_app(WM_MB_CALL, (WPARAM)fn, (LPARAM)arg); }

static void win_sync_canvas_hover_cb(void *arg) {
  int wid = (int)(intptr_t)arg;
  if (wid < 0 || wid >= MB_WINS) return;
  WinSlot *s = &win_slots[wid];
  s->hover_sync_pending = 0;
  if (!s->h || s->closing) return;
  int back = win_active;
  win_use(wid);
  win_reconcile_right_down(win_logical_rbutton_down());
  if (!ws->canvas_hovered || ws->mouse_captured_mask || ws->right_down) {
    win_use(back);
    return;
  }
  win_sync_scale_for_input(s->h);
  POINT pt;
  int leave = 0;
  if (!IsWindowVisible(s->h) || IsIconic(s->h) || !GetCursorPos(&pt)) {
    leave = 1;
  } else {
    HWND top = WindowFromPoint(pt);
    RECT cr;
    if (!top || (top != s->h && !IsChild(s->h, top)) || !ScreenToClient(s->h, &pt) || !GetClientRect(s->h, &cr) ||
        pt.y < s->top_inset_px || !PtInRect(&cr, pt)) {
      leave = 1;
    } else if (s->scale > 0.0 && mb_views_pass_through(pt.x / s->scale, (pt.y - s->top_inset_px) / s->scale)) {
      leave = 1;
    }
  }
  if (leave && mb_win_route_on_canvas_mouse_leave(&ws->canvas_hovered, ws->mouse_captured_mask, ws->right_down)) {
    pointer_by(0, 7, -1, -1, 0);
  }
  win_use(back);
}

void mb_app_sync_canvas_hover(int wid) {
  if (wid < 0 || wid >= MB_WINS) return;
  WinSlot *s = &win_slots[wid];
  if (!s->h || !s->canvas_hovered || s->hover_sync_pending) return;
  s->hover_sync_pending = 1;
  if (!mb_app_call(win_sync_canvas_hover_cb, (void *)(intptr_t)wid)) {
    s->hover_sync_pending = 0;
  }
}

void *mb_app_hwnd(void) { return hwnd; }
int mb_app_wid(void) { return win_active; }
int mb_app_may_focus(int wid) { return wid >= 0 && wid < MB_WINS && win_may_focus(&win_slots[wid]); }
int mb_app_may_focus_on_press(int wid) { return wid >= 0 && wid < MB_WINS && win_may_focus_on_press(&win_slots[wid]); }
void *mb_app_hwnd_now(void) { return ws->h; }
void *mb_app_hwnd_of(int wid) { return wid >= 0 && wid < MB_WINS ? win_slots[wid].h : NULL; }

// ---- the windows of one run (win_use, above) ----

#include "win_role_size.h"

// The window of another process in front now, before `s` takes the foreground (NULL: none, or one of ours).
static HWND win_external_fg(const WinSlot *s) {
  if (!s || !s->h) return NULL;
  HWND fg = GetForegroundWindow();
  if (!fg || fg == s->h) return NULL;
  DWORD fg_pid = 0;
  GetWindowThreadProcessId(fg, &fg_pid);
  return (fg_pid != 0 && fg_pid != GetCurrentProcessId()) ? fg : NULL;
}

static void win_restore_external_fg(WinSlot *s) {
  if (!s) return;
  HWND prev = s->restore_fg;
  s->restore_fg = NULL;
  if (!prev || prev == s->h) return;
  if (GetForegroundWindow() == s->h && IsWindow(prev) && IsWindowVisible(prev) && !IsIconic(prev)) {
    SetForegroundWindow(prev);
  }
}

static int win_is_app_active(void);
static void win_apply_slot_level(WinSlot *s);
static void win_apply_slot_level_for(WinSlot *s, int active, HWND fg_hint);

// Whether panel `s` is one whose level waits for win_front_panel: it steps down on resign, above normal, the app not
// active. win_apply_slot_level would put it under the window in front before it is given the foreground; its callers
// leave that to win_front_panel, which knows whether it took it.
static int win_level_waits(const WinSlot *s) {
  return s->panel && s->step_down_on_resign && s->desired_level > 0 && !win_is_app_active();
}

// Floating panel `s` shown and given the keys (window_focus_no_activate, an activating panel made visible): whether it
// took them (win_take_foreground). `keep_fg`: the external window in front before it kept, given the foreground back as
// the panel hides (window_focus_no_activate's), only where it took it (mb_win_fg_restore_to).
static int win_front_panel(WinSlot *s, int keep_fg) {
  HWND h = s->h;
  int waits = win_level_waits(s);
  HWND before = keep_fg ? win_external_fg(s) : NULL;
  ShowWindow(h, IsIconic(h) ? SW_RESTORE : SW_SHOW);
  int took = win_take_foreground(h);
  if (keep_fg) s->restore_fg = (HWND)mb_win_fg_restore_to(took, before ? before : s->restore_fg);
  if (took) {
    if (waits) win_apply_slot_level_for(s, 1, h);
  } else if (mb_win_stepdown_should_strip_on_refused(took, s->step_down_on_resign, s->desired_level)) {
    // Refused: unconditionally strip WS_EX_TOPMOST (even if a stale pre-call check saw active==1)
    // and place above normal windows without topmost so the user's next foreground switch covers it.
    SetWindowPos(h, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SetWindowPos(h, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  }
  return took;
}

// A secondary window was destroyed by the system or the app.
static void win_closed(int wid) {
  if (wid <= 0 || wid >= MB_WINS || !win_slot_live(&win_slots[wid])) return;
  // (its root window's cloak let go of: never left cloaked by a surface gone)
  mb_embed_root_cloak_drop(&embed_cloak_book, wid, embed_cloak_call, NULL);
  embed_cloak_timer();
  if (win_slots[wid].embed_resize_reconcile_at >= 0.0) {
    win_slots[wid].embed_resize_reconcile_at = -1.0;
    mb_render_set_window_resizing(wid, 0);
  }
  win_restore_external_fg(&win_slots[wid]);
  win_slots[wid].top_inset_px = win_slots[wid].normal_top_inset_px = 0;
  HWND closed_h = win_slots[wid].h;
  if (win_slots[wid].backdrop_host) {
    mb_win_panel_backdrop_release(closed_h);
    win_slots[wid].backdrop_host = 0;
  }
  mb_capture_surface_closed(wid);
  prepare_gone(wid);
  if (win_active == wid) win_use(0);
  if (closed_h) role_keep(&win_slots[wid], 0);
  drop_stop(wid);
  mb_views_forget(wid);
  mb_a11y_forget(wid);
  mb_render_forget(wid);
  if (closed_h) mb_win_badge_closed(closed_h);
  int was_app_closing = win_slots[wid].closing;
  int was_detaching = win_slots[wid].embed_detaching;
  win_slot_fresh(&win_slots[wid]);
  win_sync_fg_event_hook();
  win_sync_occ_event_hook();
  embed_sync_host_window_hooks();
  (void)win_sync_raw_mouse();
  if (embed_mode) {
    // If the host destroyed the parent/child HWND directly (not via mb_embed_detach),
    // notify Pion synchronously before this wid can be reused so window_trees[wid]
    // is cleanly disposed instead of leaking into the next attach on the same slot.
    if (!was_detaching && mb_win_close_should_tell(was_app_closing) && outside_cb) {
      outside_cb(MB_OUTSIDE_WINDOW, wid, 0);
    }
    tell_state();
    // (its resources kept till the device is done with them: the tick's timer set to let them go, the host's ticks
    // maybe over)
    if (mb_render_graves_kept()) embed_sync_timer(0);
    return;
  }
  // (a bare run whose first was hidden as it closed ends as the last window beside it closes: none is left to be seen)
  int beside = 0;
  for (int k = 1; k < MB_WINS; k++)
    if (win_slots[k].h && !win_slots[k].is_overlay) beside = 1;
  if (first_hidden_bare && !beside && !IsWindowVisible(hwnd)) PostQuitMessage(0);
  if (mb_win_close_should_tell(was_app_closing)) {
    unsigned cgen = mb_win_gen_next(&win_close_gen_next);
    win_slots[wid].close_tell_pending = 1;
    win_slots[wid].close_tell_gen = cgen;
    if (!post_app(WM_MB_TOLD, (WPARAM)MB_OUTSIDE_WINDOW, (LPARAM)mb_win_key(wid, cgen))) {
      win_slots[wid].close_tell_pending = 0;
    }
  }
  tell_state();
}

// UTF-16 `s` (n of its units) as UTF-8, malloc'd (NULL: none)
static char *utf8_of(const WCHAR *s, int n) {
  int m = n > 0 ? WideCharToMultiByte(CP_UTF8, 0, s, n, NULL, 0, NULL, NULL) : 0;
  char *u = (char *)malloc((size_t)m + 1);
  if (!u) return NULL;
  if (m) WideCharToMultiByte(CP_UTF8, 0, s, n, u, m, NULL, NULL);
  u[m] = 0;
  return u;
}

// A window of this run (@hostapi.window_open_id): its id, 0 where none. `what` a spec (a JSON object: role, title, w,
// h, minW, minH, inset, each left out as the first's), else the app's words for what it shows. As large as the first
// is now, down and to the right of it, its title the first's, its top row the app's as the first's, but for what the
// spec says; one of a role where the last of the role was left as it closed (roles_kept), a second of a role open
// beside the first of it down and to the right of the last one opened, never over it. Out of sight (cloaked) till its
// first frame, drawn in the round of frames under way or the next, is on the screen (held_shown_now).
static int next_win_clear, next_win_no_activate;
void mb_app_next_clear(void) {
  next_win_clear = 1;
  next_win_no_activate = 1;
}
void mb_app_next_clear_ex(int clear, int no_activate) {
  next_win_clear = clear != 0;
  next_win_no_activate = no_activate != 0;
}

static double panel_dip_scale(HWND h, int is_panel, double x, double y) {
  if (is_panel && tray_last_mon && tray_last_scale > 0.0) {
    MONITORINFO mi;
    memset(&mi, 0, sizeof mi);
    mi.cbSize = sizeof mi;
    if (GetMonitorInfoW(tray_last_mon, &mi)) {
      LONG px = (LONG)lround(x * tray_last_scale);
      LONG py = (LONG)lround(y * tray_last_scale);
      if (px >= mi.rcMonitor.left && px < mi.rcMonitor.right && py >= mi.rcMonitor.top && py < mi.rcMonitor.bottom)
        return tray_last_scale;
    }
  }
  HWND ref = h ? h : hwnd;
  UINT dpi = ref ? GetDpiForWindow(ref) : 96;
  return dpi > 0 ? dpi / 96.0 : 1.0;
}

static int parse_window_level(const jv *v, int fallback) {
  if (!v) return fallback;
  if (v->kind == 's' && v->s) {
    if (!_stricmp(v->s, "normal")) return 0;
    if (!_stricmp(v->s, "floating")) return 1;
    if (!_stricmp(v->s, "main_menu") || !_stricmp(v->s, "mainmenu")) return 2;
    if (!_stricmp(v->s, "status")) return 3;
    return fallback;
  }
  if (v->kind == 'n') {
    int n = (int)v->n;
    if (n >= 0 && n <= 3) return n;
  }
  return fallback;
}

static int win_is_app_active(void) {
  return mb_win_fg_is_ours(GetForegroundWindow());
}

static int win_effective_level(const WinSlot *s) {
  if (!s) return 0;
  return mb_win_stepdown_effective_level(s->desired_level, s->step_down_on_resign, win_is_app_active());
}

static void win_apply_slot_level_for(WinSlot *s, int active, HWND fg_hint) {
  if (!s || !s->h) return;
  (void)mb_win_stepdown_apply_z(s->h, s->desired_level, s->step_down_on_resign, active, fg_hint);
}

static void win_apply_slot_level(WinSlot *s) {
  win_apply_slot_level_for(s, win_is_app_active(), NULL);
}

static MbWinStepdownSync win_stepdown_sync;

static int win_stepdown_query_fg_cb(void *ctx, void **out_fg) {
  (void)ctx;
  HWND fg = GetForegroundWindow();
  if (out_fg) *out_fg = (void *)fg;
  return mb_win_fg_is_ours(fg);
}

static void win_stepdown_apply_slot_cb(void *ctx, int slot_idx, int active, void *fg_hint) {
  (void)ctx;
  if (slot_idx < 0 || slot_idx >= MB_WINS) return;
  WinSlot *s = &win_slots[slot_idx];
  if (s->h && !s->closing && s->step_down_on_resign) {
    win_apply_slot_level_for(s, active, (HWND)fg_hint);
  }
}

static void win_sync_resign_levels_live(void) {
  mb_win_stepdown_sync_run(&win_stepdown_sync, 0, 0, MB_WINS,
                           win_stepdown_query_fg_cb, win_stepdown_apply_slot_cb, NULL);
}

static void win_sync_resign_levels_inactive(void) {
  mb_win_stepdown_sync_run(&win_stepdown_sync, 1, 0, MB_WINS,
                           win_stepdown_query_fg_cb, win_stepdown_apply_slot_cb, NULL);
}

static void win_sync_resign_levels(int active) {
  if (active) win_sync_resign_levels_live();
  else win_sync_resign_levels_inactive();
}

static HWINEVENTHOOK win_fg_event_hook = NULL;

static void CALLBACK win_fg_event_proc(
    HWINEVENTHOOK hook, DWORD event, HWND hwnd_fg, LONG id_obj, LONG id_child,
    DWORD event_thread, DWORD event_time) {
  (void)hook;
  (void)hwnd_fg;  // WINEVENT_OUTOFCONTEXT is async: always query live GetForegroundWindow().
  (void)id_obj;
  (void)id_child;
  (void)event_thread;
  (void)event_time;
  if (event != EVENT_SYSTEM_FOREGROUND) return;
  win_sync_resign_levels_live();
}

static void win_unhook_fg_event_hook(void) {
  if (win_fg_event_hook) {
    UnhookWinEvent(win_fg_event_hook);
    win_fg_event_hook = NULL;
  }
}

static void win_sync_fg_event_hook(void) {
  int need = 0;
  for (int i = 0; i < MB_WINS; i++) {
    WinSlot *s = &win_slots[i];
    if (s->h && !s->closing && s->step_down_on_resign) {
      need = 1;
      break;
    }
  }
  if (need) {
    if (!win_fg_event_hook) {
      win_fg_event_hook = SetWinEventHook(
          EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, NULL,
          win_fg_event_proc, 0, 0, WINEVENT_OUTOFCONTEXT);
    }
  } else {
    win_unhook_fg_event_hook();
  }
}

static int win_slot_can_occlude(const WinSlot *w) {
  if (!w || !w->h || w->closing) return 0;
  if (looked_at_run() || w->is_embedded_texture || w->is_embedded_child || w->held) return 0;
  if (w == &win_slots[0] && ((window_held && !window_shown) || win0_reveal)) return 0;
  if (!IsWindowVisible(w->h) || IsIconic(w->h)) return 0;
  if (GetForegroundWindow() == w->h) return 0;
  return 1;
}

// The first, else any ordinary window: whose messages bring a look.
static HWND win_occlusion_target(void) {
  if (hwnd) return hwnd;
  for (int k = 0; k < MB_WINS; k++) {
    WinSlot *s = &win_slots[k];
    if (s->h && !s->closing && !s->is_embedded_child && !s->is_embedded_texture) return s->h;
  }
  return NULL;
}

// The windows the probe passes by as covers: ours that are seen through.
static int win_occlusion_skips(HWND *skip) {
  int n = 0;
  for (int j = 0; j < MB_WINS; j++) {
    if (win_slots[j].h && !win_slots[j].closing && (win_slots[j].clear || win_slots[j].backdrop != 0))
      skip[n++] = win_slots[j].h;
  }
  return n;
}

// What a look saw kept for the next ones, and what brings them (win_occlusion_watch.h).
static void win_occlusion_follow(void) {
  MbWinOccSeenAll now = {0};
  if (!looked_at_run() && !embed_mode) {
    now.target = win_occlusion_target();
    now.msg = WM_MB_OCC_CHECK;
    for (int k = 0; k < MB_WINS; k++) {
      const WinSlot *w = &win_slots[k];
      if (win_slot_live(w) && win_slot_can_occlude(w)) now.wins[now.n++] = (MbWinOccSeen){w->h, w->occluded};
    }
    now.skip_n = win_occlusion_skips(now.skip);
  }
  if (mb_win_occ_follow(&now, win_render_suspended())) win_occlusion_schedule_check();
}

static void win_occlusion_schedule_check(void) {
  if (looked_at_run() || embed_mode) return;
  mb_win_occ_ask(win_occlusion_target(), WM_MB_OCC_CHECK);
}

static void win_occlusion_clear_immediate(WinSlot *w) {
  if (!w || !w->occluded) return;
  w->occluded = 0;
  if (w->h && IsWindowVisible(w->h) && !IsIconic(w->h) && !win_render_suspended()) {
    mb_win_restore_frame_on_show(&w->want_frame, &w->deferred_frame, 1);
    if (embed_mode) embed_schedule_wake();
  }
  tell_state();
}

static int win_occlusion_refresh_slot(int wid) {
  if (wid < 0 || wid >= MB_WINS) return 0;
  WinSlot *w = &win_slots[wid];
  if (!win_slot_live(w) || w->closing) return 0;
  int next = 0;
  if (win_slot_can_occlude(w)) {
    HWND skip[MB_WINS];
    int skip_n = win_occlusion_skips(skip);
    next = mb_win_probe_hwnd_occluded_ex(w->h, skip, skip_n);
  }
  if (next == w->occluded) return 0;
  w->occluded = next;
  if (next) {
    mb_win_defer_frame_on_away(&w->want_frame, &w->paced_at, &w->paced_margin, &w->deferred_frame,
                               mb_render_adaptive_settling(wid));
  } else if (w->h && IsWindowVisible(w->h) && !IsIconic(w->h) && !win_render_suspended()) {
    mb_win_restore_frame_on_show(&w->want_frame, &w->deferred_frame, 1);
    if (embed_mode) embed_schedule_wake();
  }
  return 1;
}

static void win_occlusion_refresh_all(void) {
  mb_win_occ_taken();
  int changed = 0;
  for (int k = 0; k < MB_WINS; k++) {
    if (win_occlusion_refresh_slot(k)) changed = 1;
  }
  win_occlusion_follow();
  if (changed) tell_state();
}

static void win_sync_occ_event_hook(void) {
  int need = 0;
  if (!looked_at_run() && !embed_mode) {
    for (int i = 0; i < MB_WINS; i++) {
      WinSlot *s = &win_slots[i];
      if (s->h && !s->closing && !s->is_embedded_child && !s->is_embedded_texture) {
        need = 1;
        break;
      }
    }
  }
  if (need) {
    mb_win_occ_listen(win_occlusion_schedule_check);
    // (a look asked of a window closed since never came)
    mb_win_occ_taken();
    win_occlusion_schedule_check();
  } else {
    mb_win_occ_stop();
  }
}

static int win_sync_exclude_capture(WinSlot *s, int force_set, int state_on_refusal);

static int win_apply_ignores_mouse(WinSlot *s) {
  if (!s || !s->h) return 0;
  if ((GetWindowLongW(s->h, GWL_STYLE) & WS_CHILD) != 0) return 1;
  LONG_PTR cur = GetWindowLongPtrW(s->h, GWL_EXSTYLE);
  int drag_active = (s->mouse_captured_mask != 0 || s->right_down != 0 || GetCapture() == s->h) ? 1 : 0;
  // (held cloaked, closing or hidden: through whatever its regions, as the Mac's held window at alpha 0)
  int eff = mb_win_effective_ignores(s->ignores_mouse, win_slot_cloaked(s), s->closing, win_slot_hidden(s),
                                     win_hit_region(s), s->hit_cursor_inside, drag_active);
  int need_lwa = 0;
  uint32_t next_u = mb_win_ignores_mouse_ex_style(
      (uint32_t)cur, eff, &s->layered_by_ignores, s->no_redir, &need_lwa);
  const LONG_PTR click_bits = (LONG_PTR)(WS_EX_LAYERED | WS_EX_TRANSPARENT);
  LONG_PTR next = (cur & ~click_bits) | ((LONG_PTR)next_u & click_bits);
  int refreshed = 1;
  if (next != cur) {
    SetWindowLongPtrW(s->h, GWL_EXSTYLE, next);
    if (need_lwa) SetLayeredWindowAttributes(s->h, 0, 255, LWA_ALPHA);
    refreshed = SetWindowPos(s->h, NULL, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED) ? 1 : 0;
    // On build 20348, an unshown window's GetWindowDisplayAffinity read-back dropped to WDA_NONE after
    // stripping WS_EX_LAYERED | WS_EX_TRANSPARENT. On live windows, two mutation runs with this block
    // removed showed exclusion staying intact in capture and let-in still working; kept defensively for
    // hidden windows and untested Windows builds.
    if (s->exclude_capture && !s->syncing_exclude_capture) win_sync_exclude_capture(s, 0, s->exclude_capture);
  }
  // (out of reach whatever its regions: a capture let go of; a region's edge crossed never lets go of one)
  if (win_slot_click_through(s) && GetCapture() == s->h) {
    s->mouse_captured_mask = 0;
    ReleaseCapture();
  }
  LONG_PTR actual = GetWindowLongPtrW(s->h, GWL_EXSTYLE);
  return (refreshed && (actual & click_bits) == (next & click_bits)) ? 1 : 0;
}

static void win_hit_rects_refresh_slot(WinSlot *s) {
  if (!s || !s->h || s->closing) return;
  if ((GetWindowLongW(s->h, GWL_STYLE) & WS_CHILD) != 0) return;
  if (win_hit_region(s)) {
    POINT p;
    RECT c;
    if (GetCursorPos(&p) && ScreenToClient(s->h, &p) && GetClientRect(s->h, &c)) {
      double k = win_scale(s->h);
      if (k <= 0.0) k = 1.0;
      // (click regions as said, cut by the rounded corners' outside: hit_rects.h mb_hit_region_takes)
      LONG height = c.bottom - c.top - s->top_inset_px;
      s->hit_cursor_inside = p.y >= s->top_inset_px &&
          mb_hit_region_takes(&s->hit_rects, s->corner_hit_r, p.x / k, (p.y - s->top_inset_px) / k,
                              0.5 / k, (c.right - c.left) / k, height > 0 ? height / k : 0.0);
    } else {
      // (where the pointer is not known: regions said pass it through as ever, rounded corners alone take it)
      s->hit_cursor_inside = s->hit_rects.active ? 0 : 1;
    }
  } else {
    s->hit_cursor_inside = 0;
  }
  win_apply_ignores_mouse(s);
}

static void win_hit_rects_refresh_all(void) {
  if (!raw_mouse_hit_active) return;
  for (int i = 0; i < MB_WINS; i++) {
    WinSlot *s = &win_slots[i];
    if (s->h && !s->closing && win_hit_region(s) && !s->ignores_mouse) {
      win_hit_rects_refresh_slot(s);
    }
  }
}

static HMONITOR win_monitor_at_cursor(void);

// Shown: visible, not minimized, not held out of sight (window_hold, a reveal: cloaked by DWM, IsWindowVisible yet true),
// not hidden by the app, not closing.
static int win_place_anchor_ok(int k) {
  const WinSlot *s = &win_slots[k];
  if (!s->h || s->closing || s->held || s->is_overlay || !IsWindowVisible(s->h) || IsIconic(s->h)) return 0;
  return k == 0 ? !window_hidden && !(window_held && !window_shown) : !s->hidden_by_app;
}

// The window a new one opens beside (window_place.h mb_place_pick_anchor_from): the one the app acts from (the one it
// names, `from_wid`, else in place, else the active or foreground one of its own, else the first, else another), shown,
// while the app is in the foreground.
// None in the background (a notification, a hot key, a tray), so the window opens on the pointer's monitor rather than
// over a hidden or distant window. A run nobody looks at anchors as though it were in front.
static HWND win_place_anchor(int from_wid) {
  HWND fg = GetForegroundWindow();
  DWORD pid = 0;
  int front = looked_at_run() || (fg && GetWindowThreadProcessId(fg, &pid) && pid == GetCurrentProcessId());
  unsigned char ok[MB_WINS];
  int key = -1;
  HWND active = GetActiveWindow();
  for (int k = 0; k < MB_WINS; k++) {
    ok[k] = (unsigned char)win_place_anchor_ok(k);
    if (key < 0 && win_slots[k].h && (win_slots[k].h == active || win_slots[k].h == fg)) key = k;
  }
  int at = mb_place_pick_anchor_from(front, 0, from_wid, ok, MB_WINS, win_active, key);
  return at >= 0 ? win_slots[at].h : NULL;
}

// The monitor a window opens on with nothing to open beside: the pointer's; a run nobody looks at, the first
// window's, never where the person running it left the pointer.
static HMONITOR win_place_fallback_monitor(void) {
  if (looked_at_run() && hwnd) return MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY);
  return win_monitor_at_cursor();
}

// The frame (pixels at `dpi`) around a client area of `w` x `h` points: a window's least size where it opens.
static void win_least_frame(const WinSlot *w, double pw, double ph, UINT dpi, int framed, double *out_w, double *out_h) {
  RECT r = {0, 0, (LONG)lround(pw * dpi / 96.0), (LONG)lround(ph * dpi / 96.0)};
  if (framed) window_for_client_top(&r, dpi, w->inset, win_normal_top_inset(w));
  *out_w = pw > 0 ? (double)(r.right - r.left) : 0.0;
  *out_h = ph > 0 ? (double)(r.bottom - r.top) : 0.0;
}

static int win_os_supports_exclude_from_capture(void) {
  static int cached = -1;
  if (cached >= 0) return cached;
  typedef LONG(WINAPI * RtlGetVersionFn)(OSVERSIONINFOW *);
  HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
  if (!ntdll) return (cached = 0);
  RtlGetVersionFn fn = (RtlGetVersionFn)GetProcAddress(ntdll, "RtlGetVersion");
  if (!fn) return (cached = 0);
  OSVERSIONINFOW vi = {sizeof vi};
  if (fn(&vi) != 0) return (cached = 0);
  cached = mb_win_overlay_build_supported((uint32_t)vi.dwMajorVersion, (uint32_t)vi.dwBuildNumber) ? 1 : 0;
  return cached;
}

static int win_overlay_exclusion_supported(void) {
  static int cached = -1;
  if (cached >= 0) return cached;
  if (!*win_class) return 0;
  DWORD err = 0;
  int res = mb_win_overlay_exclusion_probe(win_class, GetModuleHandleW(NULL), &err);
  if (res < 0) return 0; // CreateWindowExW failed: inconclusive, retry on next query without caching or logging.
  cached = res ? 1 : 0;
  if (!cached) {
    fprintf(stderr, "window: overlays unavailable: SetWindowDisplayAffinity refused an overlay window (error %lu)\n",
            (unsigned long)err);
  }
  return cached;
}

static HWND win_slot_real_hwnd(int slot_id) {
  if (slot_id < 0 || slot_id >= MB_WINS) return NULL;
  WinSlot *s = &win_slots[slot_id];
  if (s->closing || s->is_embedded_texture || s->is_overlay) return NULL;
  if (slot_id == 0) return hwnd;
  return s->h;
}

static int win_open_overlay(int wid, const jv *spec) {
  if (embed_mode) {
    fprintf(stderr, "window: overlay not opened: embedded host\n");
    return 0;
  }
  if (looked_at_run()) {
    fprintf(stderr, "window: overlay not opened: driven run\n");
    return 0;
  }
  if (!mb_render_dcomp()) {
    fprintf(stderr, "window: overlay not opened: no composed render surface (render_ready=%d dcomp=0)\n", render_ready);
    return 0;
  }
  if (!win_os_supports_exclude_from_capture()) {
    fprintf(stderr, "window: overlay not opened: needs Windows 10 2004\n");
    return 0;
  }
  if (!win_overlay_exclusion_supported()) {
    fprintf(stderr, "window: overlay not opened: overlay capture exclusion probe did not pass\n");
    return 0;
  }
  const jv *cover_v = jget(spec, "coverOf");
  if (!cover_v || cover_v->kind != 'n') {
    fprintf(stderr, "window: overlay not opened: no coverOf\n");
    return 0;
  }
  int cover_wid = -1;
  if (!mb_win_overlay_parse_wid(jnum(spec, "coverOf", -1.0), MB_WINS, &cover_wid)) {
    fprintf(stderr, "window: overlay not opened: invalid coverOf\n");
    return 0;
  }
  HWND cover_h = win_slot_real_hwnd(cover_wid);
  if (!cover_h) {
    fprintf(stderr, "window: overlay not opened: window %d not found\n", cover_wid);
    return 0;
  }
  const jv *below_v = jget(spec, "below");
  int has_below = 0;
  HWND below_h = NULL;
  if (below_v) {
    if (below_v->kind != 'n') {
      fprintf(stderr, "window: overlay not opened: below is not a number\n");
      return 0;
    }
    has_below = 1;
    int below_wid = -1;
    if (!mb_win_overlay_parse_wid(jnum(spec, "below", -1.0), MB_WINS, &below_wid)) {
      fprintf(stderr, "window: overlay not opened: invalid below\n");
      return 0;
    }
    below_h = win_slot_real_hwnd(below_wid);
    if (!below_h) {
      fprintf(stderr, "window: overlay not opened: below window %d not found\n", below_wid);
      return 0;
    }
  }
  RECT rc;
  HWND below_root = NULL;
  if (!mb_win_overlay_resolve_target(cover_h, below_h, has_below, &rc, &below_root)) {
    fprintf(stderr, "window: overlay not opened: no monitor for the covered window\n");
    return 0;
  }

  WinSlot *w = &win_slots[wid];
  win_slot_fresh(w);
  DWORD ex = mb_win_overlay_create_ex_style();
  DWORD st = mb_win_overlay_style();
  w->no_redir = 1;
  win_making = wid;
  HWND h = CreateWindowExW(ex, win_class, L"", st, rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top, NULL,
                           NULL, GetModuleHandleW(NULL), NULL);
  DWORD create_err = h ? 0 : GetLastError();
  win_making = -1;
  if (!h) {
    fprintf(stderr, "window: overlay not opened: CreateWindowEx failed (error %lu)\n", (unsigned long)create_err);
    win_slot_fresh(w);
    return 0;
  }
  w->h = h;
  w->is_overlay = 1;
  w->clear = 1;
  w->no_activate = 1;
  w->ignores_mouse = 1;
  w->desired_level = has_below ? 0 : 3;
  w->step_down_on_resign = 0;
  w->hidden_by_app = 0;
  w->scale = GetDpiForWindow(h) / 96.0;
  DWORD step_err = 0;
  const char *step_name = NULL;
  if (!mb_win_overlay_exclude_then_click_through(h, &step_err, &step_name)) {
    fprintf(stderr, "window: overlay not opened: %s failed (error %lu)\n",
            step_name ? step_name : "exclude_then_click_through", (unsigned long)step_err);
    win_slot_fresh(w);
    DestroyWindow(h);
    return 0;
  }
  ImmAssociateContextEx(h, NULL, 0);
  // Strict transparent composed swap chain (clear_bg=3, never_opaque): refuses HWND opaque fallback at both
  // initial open and device rebuild, unaffected by INVAR_ALLOW_OPAQUE_CLEAR=1. Also sets rw->clear = 1.
  if (!mb_render_open_ex(wid, h, 3)) {
    fprintf(stderr, "window: overlay not opened: no composed render surface (render_ready=%d dcomp=%d)\n",
            render_ready, mb_render_dcomp() != NULL ? 1 : 0);
    mb_render_forget(wid);
    win_slot_fresh(w);
    DestroyWindow(h);
    return 0;
  }
  if (!mb_win_overlay_order(h, below_root)) {
    DWORD order_err = GetLastError();
    fprintf(stderr, "window: overlay not opened: ordering failed (error %lu)\n", (unsigned long)order_err);
    mb_render_forget(wid);
    win_slot_fresh(w);
    DestroyWindow(h);
    return 0;
  }
  w->held = cloak(h, TRUE) ? 1 : 0;
  ShowWindow(h, SW_SHOWNOACTIVATE);
  w->want_frame = 1;
  return wid;
}

static int win_open(moonbit_string_t what) {
  int clear = next_win_clear;
  int no_activate = next_win_no_activate;
  next_win_clear = 0;
  next_win_no_activate = 0;
  if (!hwnd || !*win_class) return 0;
  int wid = 0;
  for (int k = 1; k < MB_WINS; k++)
    if (mb_win_slot_can_open(win_slot_live(&win_slots[k]), win_slots[k].close_tell_pending)) {
      wid = k;
      break;
    }
  if (!wid) return 0;
  // (its spec, where `what` is one)
  jv spec;
  memset(&spec, 0, sizeof spec);
  int n = what ? Moonbit_array_length(what) : 0;
  char *u = n && what[0] == '{' ? utf8_of(what, n) : NULL;
  const char *at = u;
  if (u && !jparse(&at, &spec, 0)) {
    jv_free(&spec);
    memset(&spec, 0, sizeof spec);
  }
  const jv *overlay_v = jget(&spec, "overlay");
  if (overlay_v && overlay_v->kind == 't') {
    int ov_wid = win_open_overlay(wid, &spec);
    jv_free(&spec);
    free(u);
    return ov_wid;
  }
  const jv *panel_v = jget(&spec, "panel");
  int panel = panel_v && panel_v->kind == 't';
  const jv *borderless_v = jget(&spec, "borderless");
  int borderless = !panel && borderless_v && borderless_v->kind == 't';
  int desired_level = parse_window_level(jget(&spec, "level"), panel ? 3 : 0);
  const jv *step_down_v = jget(&spec, "stepDownOnResign");
  int step_down = step_down_v && step_down_v->kind == 't';
  const jv *clear_v = jget(&spec, "clear");
  if (clear_v && (clear_v->kind == 't' || clear_v->kind == 'f')) clear = clear_v->kind == 't';
  else if (panel) clear = 1;
  const jv *no_act_v = jget(&spec, "noActivate");
  if (no_act_v && (no_act_v->kind == 't' || no_act_v->kind == 'f')) no_activate = no_act_v->kind == 't';
  const jv *act_press_v = jget(&spec, "activateOnPress");
  int no_activate_on_press = act_press_v && act_press_v->kind == 'f';
  const jv *ign_v = jget(&spec, "ignoresMouseEvents");
  int ignores_mouse = ign_v && ign_v->kind == 't';
  // (a rounded panel or borderless window: composition clips, win_backdrop.h; kept warm while hidden: win_render.h)
  double corner_radius = mb_win_corner_radius_norm(jnum(&spec, "cornerRadius", 0.0));
  const jv *warm_v = jget(&spec, "keepWarm");
  int keep_warm = warm_v && warm_v->kind == 't';
  const jv *excl_v = jget(&spec, "excludeFromCapture");
  int exclude_capture = excl_v && excl_v->kind == 't';
  const jv *vis_v = jget(&spec, "visible");
  int want_visible = !(vis_v && vis_v->kind == 'f');
  const jv *x_v = jget(&spec, "x"), *y_v = jget(&spec, "y");
  int has_x = x_v && x_v->kind == 'n', has_y = y_v && y_v->kind == 'n';
  double spec_x = has_x ? jnum(&spec, "x", 0.0) : 0.0, spec_y = has_y ? jnum(&spec, "y", 0.0) : 0.0;
  const jv *inset_v = jget(&spec, "inset");
  WinSlot *w = &win_slots[wid];
  win_slot_fresh(w);
  const char *role = jtext(&spec, "role");
  w->tray_menu = !strcmp(role, "tray_menu");
  w->clear = clear;
  mb_role_init(&w->size_role, role, panel, borderless, has_x || has_y);
  w->min_w = jnum(&spec, "minW", 0) > 0 ? jnum(&spec, "minW", 0) : setup_min_w;
  w->min_h = jnum(&spec, "minH", 0) > 0 ? jnum(&spec, "minH", 0) : setup_min_h;
  w->inset = (panel || clear || borderless) ? 0
                                            : (inset_v && (inset_v->kind == 't' || inset_v->kind == 'f') ? inset_v->kind == 't' : setup_inset);
  static int opened;
  w->opened = ++opened;
  RECT fr;
  GetWindowRect(hwnd, &fr);
  WCHAR title[256];
  const char *given = jtext(&spec, "title");
  if (!*given || !MultiByteToWideChar(CP_UTF8, 0, given, -1, title, 256)) {
    if (!GetWindowTextW(hwnd, title, 256)) title[0] = 0;
  }
  title[255] = 0;
  UINT dpi = GetDpiForWindow(hwnd);
  UINT first_dpi = dpi ? dpi : 96;
  // its monitor, where it gives no place: with restoreScreen (ordinary role window, no live sibling, not atCursor),
  // the online monitor holding its saved frame; else the window the app acts from's, else the pointer's (window_place.h)
  const jv *at_cursor_v = jget(&spec, "atCursor");
  int at_cursor = at_cursor_v && at_cursor_v->kind == 't';
  const jv *rs_v = jget(&spec, "restoreScreen");
  int restore_screen = rs_v && rs_v->kind == 't';
  const jv *from_v = jget(&spec, "fromWindow");
  int from_wid = from_v && from_v->kind == 'n' ? mb_place_from_wid(jnum(&spec, "fromWindow", -1.0)) : -1;
  HWND anchor = NULL;
  HMONITOR target = NULL;
  int saved_matched = 0;
  if (!has_x && !has_y) {
    HMONITOR saved_mon = role_restore_monitor(w, at_cursor, restore_screen);
    if (saved_mon) {
      target = saved_mon;
      saved_matched = 1;
      anchor = NULL;
    } else {
      anchor = at_cursor ? NULL : win_place_anchor(from_wid);
      target = anchor ? MonitorFromWindow(anchor, MONITOR_DEFAULTTONEAREST)
                      : (at_cursor ? win_monitor_at_cursor() : win_place_fallback_monitor());
    }
    if (target) dpi = (UINT)lround(monitor_scale(target) * 96);
  }
  double k = (has_x || has_y) ? panel_dip_scale(NULL, panel, spec_x, spec_y) : (dpi ? dpi / 96.0 : 1.0);
  // its size: the spec's (points, a client area at the target scale, framed as the window's: window_for_client),
  // else the first's (at the target's scale)
  int x = fr.left + (int)lround(32 * wid * k), y = fr.top + (int)lround(32 * wid * k);
  int cx = MulDiv(fr.right - fr.left, (int)(dpi ? dpi : 96), (int)first_dpi);
  int cy = MulDiv(fr.bottom - fr.top, (int)(dpi ? dpi : 96), (int)first_dpi);
  double spec_w = jnum(&spec, "w", 0), spec_h = jnum(&spec, "h", 0);
  if (spec_w > 0 || spec_h > 0) {
    RECT c;
    GetClientRect(hwnd, &c);
    RECT r = {0, 0, spec_w > 0 ? (LONG)lround(spec_w * k) : MulDiv(c.right - c.left, (int)(dpi ? dpi : 96), (int)first_dpi),
              spec_h > 0 ? (LONG)lround(spec_h * k) : MulDiv(c.bottom - c.top - win_slots[0].top_inset_px, (int)(dpi ? dpi : 96), (int)first_dpi)};
    if (!panel && !clear && !borderless) window_for_client(&r, dpi, w->inset);
    cx = r.right - r.left, cy = r.bottom - r.top;
  }
  int used_role_kept = !has_x && !has_y &&
      role_kept_ex(w, target, anchor, mb_place_anchor_step(wid, k), saved_matched, &x, &y, &cx, &cy);
  if (has_x || has_y) {
    if (has_x) x = (int)lround(spec_x * k);
    if (has_y) y = (int)lround(spec_y * k);
  } else if (!used_role_kept) {
    MONITORINFO mi = {0};
    mi.cbSize = sizeof mi;
    if (target && GetMonitorInfoW(target, &mi)) {
      // (its minimum held to the target as a kept role's is, role_fit: what WM_GETMINMAXINFO enforces as it is made)
      win_hold_least(w, dpi ? dpi : 96, mi.rcWork, 1);
      MbPlaceIn in = {0};
      in.bounds = role_place_rect(mi.rcMonitor);
      in.work = role_place_rect(mi.rcWork);
      in.want_w = (double)cx, in.want_h = (double)cy;
      // (framed as WM_GETMINMAXINFO frames it, whatever the window's style)
      win_least_frame(w, w->min_w, w->min_h, dpi ? dpi : 96, 1, &in.least_w, &in.least_h);
      in.anchor_step = mb_place_anchor_step(wid, k);
      RECT ar;
      // (a panel or a borderless window: centred on the target, never cascaded)
      if (anchor && !panel && !borderless && MonitorFromWindow(anchor, MONITOR_DEFAULTTONEAREST) == target &&
          GetWindowRect(anchor, &ar)) {
        in.has_anchor = 1;
        in.anchor = role_place_rect(ar);
      }
      MbPlaceRect at;
      mb_place_window(&in, &at);
      x = (int)lround(at.x), y = (int)lround(at.y);
      cx = (int)lround(at.w), cy = (int)lround(at.h);
    }
  }
  jv_free(&spec);
  free(u);
  int backdrop_supported = win_supports_backdrop();
  DWORD ex = (DWORD)mb_win_toplevel_ex_style_rounded(panel, borderless, clear, backdrop_supported, corner_radius);
  DWORD st = (panel || clear || borderless) ? WS_POPUP : WS_OVERLAPPEDWINDOW;
  w->no_redir = (ex & WS_EX_NOREDIRECTIONBITMAP) != 0;
  win_making = wid;
  HWND h = CreateWindowExW(ex, win_class, title, st, x, y, cx, cy, NULL, NULL, GetModuleHandleW(NULL),
                           NULL);
  win_making = -1;
  if (!h) {
    win_slot_fresh(w);
    return 0;
  }
  w->h = h;
  w->panel = panel;
  w->borderless = borderless;
  w->keep_warm = keep_warm;
  w->corner_radius = panel || borderless ? corner_radius : 0.0;
  // Opt in before creating either composition target. The attribute belongs to the HWND,
  // so disposing the lower target must leave it set for the next backdrop on this window.
  if (mb_win_wants_host_brush(panel, borderless, clear, w->no_redir, backdrop_supported, corner_radius)) {
    BOOL enable = TRUE;
    w->host_brush_enabled = SUCCEEDED(DwmSetWindowAttribute(h, MB_DWMWA_USE_HOSTBACKDROPBRUSH, &enable, sizeof enable));
  }
  w->desired_level = desired_level;
  w->step_down_on_resign = step_down;
  w->no_activate = no_activate;
  w->no_activate_on_press = no_activate_on_press;
  w->ignores_mouse = ignores_mouse;
  w->hidden_by_app = !want_visible;
  win_sync_fg_event_hook();
  win_sync_occ_event_hook();
  if (!clear && !panel && !borderless) allow_taskbar_button_msg(h);
  w->scale = GetDpiForWindow(h) / 96.0;
  // (an inset window's frame without the title bar, as the first's: WM_NCCALCSIZE)
  if (!clear && !panel && !borderless)
    SetWindowPos(h, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
  else if (panel || borderless)
    SetWindowPos(h, NULL, x, y, cx, cy, SWP_NOZORDER | SWP_NOACTIVATE);
  if (w->desired_level > 0 || w->panel || w->step_down_on_resign)
    win_apply_slot_level(w);
  if (exclude_capture) {
    w->exclude_capture = 1;
    win_sync_exclude_capture(w, 1, 0);
  }
  if (w->ignores_mouse)
    win_apply_ignores_mouse(w);
  ImmAssociateContextEx(h, NULL, 0);
  if (!mb_render_open(wid, h)) {
    win_slot_fresh(w);
    win_sync_fg_event_hook();
    win_sync_occ_event_hook();
    DestroyWindow(h);
    return 0;
  }
  win_refresh_top_inset(w);
  if (w->inset && !panel && !clear && !borderless && w->top_inset_px > 0 && !w->full_screen && !IsZoomed(h)) {
    int base_top = 0;
    if (spec_w <= 0 && spec_h <= 0 && !used_role_kept && win_slots[0].inset)
      base_top = MulDiv(win_slots[0].top_inset_px, (int)(dpi ? dpi : 96), (int)first_dpi);
    int delta = w->top_inset_px - base_top;
    RECT wr;
    MONITORINFO mi = {0};
    mi.cbSize = sizeof mi;
    if (delta && GetWindowRect(h, &wr) && GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi)) {
      LONG nh = wr.bottom - wr.top + delta;
      LONG ny = wr.top;
      if (nh > mi.rcWork.bottom - mi.rcWork.top) nh = mi.rcWork.bottom - mi.rcWork.top;
      if (ny + nh > mi.rcWork.bottom) ny = mi.rcWork.bottom - nh;
      if (ny < mi.rcWork.top) ny = mi.rcWork.top;
      SetWindowPos(h, NULL, wr.left, ny, wr.right - wr.left, nh, SWP_NOZORDER | SWP_NOACTIVATE);
    }
  }
  if (clear) mb_render_set_clear(wid, 1);
  else title_dark_of(h);
  if (w->corner_radius > 0.0) mb_render_set_panel_changed(wid, win_panel_changed);
  win_sync_panel(wid, w);
  if (keep_warm) mb_render_set_keep_warm(wid, 1);
  drop_start(wid);
  w->held = cloak(h, TRUE) ? 1 : 0;
  // (cloaked till its first frame, or opened hidden: clicks pass through it till it is shown, held_shown_now)
  win_apply_ignores_mouse(w);
  ShowWindow(h, (!want_visible || no_activate) ? SW_SHOWNOACTIVATE : SW_SHOW);
  w->want_frame = 1;
  return wid;
}

// The windows of this run (host_native.pion's `windows`): 0 whether they open in it (yes, but in a window that is a run
// of its own, INVAR_WINDOW), 1 one opened, 2 one to the front, 3 one closed by the app, 4 the window in place now, 5 a
// window's title set to `what` (`wid` -1: the window in place's). 2 with `wid` 0 brings the first back (put away or
// hidden: bring_back).
static HMONITOR win_monitor_at_cursor(void);

int32_t mb_host_windows(int32_t op, int32_t wid, moonbit_string_t what) {
  // (a window being closed none to act on: brought to the front, closed again, shown, moved, titled, its frame asked,
  // its state or its input method's read: its tree let go of, its WM_CLOSE to come)
  WinSlot *open_slot = win_slot_open(wid);
  HWND h = open_slot ? open_slot->h : NULL;
  switch (op) {
    case 0: return !window_run();
    case 1: return first_refused("window_open_here") ? 0 : win_open(what);
    case 2:
      // (1: window is live and brought to front or deferred until uncloak; 0: window does not exist or is closing)
      if (wid == 0) {
        // (not made yet: shown in front as the run shows it, or as the app shows it where it is held back)
        if (first_held()) {
          mb_host_window_show();
          return 1;
        }
        if (!mb_win_front_op_result(hwnd != NULL, win_slots[0].closing)) return 0;
        notice_front_seq++;
        bring_back();
        return 1;
      }
      if (!mb_win_front_op_result(h != NULL, open_slot ? open_slot->closing : 1)) return 0;
      if (open_slot && open_slot->is_overlay) return 0;
      notice_front_seq++;
      if ((GetWindowLongW(h, GWL_STYLE) & WS_CHILD) != 0) {
        if (IsIconic(h)) ShowWindow(h, SW_RESTORE);
        SetForegroundWindow(h);
        return 1;
      }
      if (mb_win_front_defer_if_held(open_slot->held, &open_slot->front_on_uncloak)) {
        open_slot->want_frame = 1;
        return 1;
      }
      win_front_top_level(h);
      return 1;
    // (closed after the frame the app asked it in: never in the middle of drawing it. Its tree is let go of already
    // (ui's window_close_inner): it goes out of sight now (cloaked) and is drawn, presented and waited for no more, so
    // nothing that holds up the frames after (a present, the compositor) keeps it on the screen till WM_CLOSE is taken)
    case 3:
      if (h) {
        WinSlot *s = &win_slots[wid];
        if (!s->is_overlay) {
          win_restore_external_fg(s);
          // (where it was, kept for the next of its role now: one opened as it closes goes there, not beside it)
          role_keep(s, 0);
        }
        s->closing = 1;
        mb_win_front_clear(&s->front_on_uncloak);
        s->want_frame = 0;
        s->paced_at = -1.0;
        mb_non_mod_keys_clear(&s->phys_non_mod_keys);
        cloak(h, TRUE);
        // (hidden and through at once: a cloaked window is still where WindowFromPoint looks, its WM_CLOSE to come)
        ShowWindow(h, SW_HIDE);
        win_apply_ignores_mouse(s);
        (void)win_sync_raw_mouse();
        PostMessageW(h, WM_CLOSE, 0, 0);
      } else if (wid > 0 && wid < MB_WINS && !win_slot_live(&win_slots[wid]) && win_slots[wid].close_tell_pending) {
        win_slots[wid].close_tell_pending = 0;
      }
      return 0;
    case 9: {
      if (!h || win_slot_is_overlay(wid)) return 0;
      WinSlot *s = &win_slots[wid];
      s->hidden_by_app = 0;
      win_reshow_hold(s);
      if ((s->desired_level > 0 || s->step_down_on_resign || s->panel) && !win_level_waits(s)) win_apply_slot_level(s);
      // (a panel: 1 only where it took the keys, win_front_panel; another window is raised without them)
      int took = 1;
      if (s->panel) {
        took = win_front_panel(s, 1);
      } else {
        SetWindowPos(h, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
      }
      // (shown: its clicks taken again where it takes them, whether it has click regions or none)
      win_hit_rects_refresh_slot(s);
      (void)win_sync_raw_mouse();
      s->want_frame = 1;
      tell_state();
      return took;
    }
    case 10: {
      if (!h || win_slot_is_overlay(wid) || (GetWindowLongW(h, GWL_STYLE) & WS_CHILD) != 0) return 0;
      WinSlot *s = &win_slots[wid];
      HMONITOR mon = win_monitor_at_cursor();
      MONITORINFO mi;
      memset(&mi, 0, sizeof mi);
      mi.cbSize = sizeof mi;
      if (!mon || !GetMonitorInfoW(mon, &mi)) return 0;
      SetWindowPos(h, NULL, mi.rcMonitor.left, mi.rcMonitor.top, 0, 0,
                   SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
      tray_last_mon = NULL;
      tray_last_scale = 0.0;
      UINT ndpi = GetDpiForWindow(h);
      if (ndpi > 0) s->scale = ndpi / 96.0;
      s->want_frame = 1;
      return 1;
    }
    case 4: return win_active;
    case 5: {
      int target = wid < 0 ? win_active : wid;
      if (win_slot_is_overlay(target)) return 0;
      HWND t = target == 0 ? win_slots[0].h : win_slot_open(target) ? win_slots[target].h : NULL;
      int n = what ? Moonbit_array_length(what) : 0;
      // (the first window's, said before it is made: its title as it is made, mb_host_run)
      if (!t && target == 0 && first_held()) {
        WCHAR *said = (WCHAR *)calloc((size_t)n + 1, sizeof(WCHAR));
        if (!said) return 0;
        if (n) memcpy(said, what, (size_t)n * sizeof(WCHAR));
        free(first_title_said);
        first_title_said = said;
        return 1;
      }
      if (!t) return 0;
      WCHAR *title = (WCHAR *)calloc((size_t)n + 1, sizeof(WCHAR));
      if (!title) return 0;
      if (n) memcpy(title, what, (size_t)n * sizeof(WCHAR));
      SetWindowTextW(t, title);
      free(title);
      return 1;
    }
    case 6: {
      int slot_live[MB_WINS];
      for (int k = 0; k < MB_WINS; k++) slot_live[k] = win_slot_live(&win_slots[k]) && !win_slots[k].closing;
      int target = mb_win_embed_resolve_op6_target(embed_mode, wid, win_active, MB_WINS, slot_live);
      if (target < 0) return 0;
      win_slots[target].want_frame = 1;
      outside_owe(&win_slots[target]);
      if (embed_mode) embed_schedule_wake();
      return 1;
    }
    case 7:
      return !presenting;
    // (what window `wid` is now: 8 | win_state_bits_slot, 0 none such)
    case 8: {
      // (the first window not made yet: there to be, not shown)
      if (wid == 0 && first_held()) return 8;
      if (wid < 0 || wid >= MB_WINS || !win_slot_live(&win_slots[wid]) || win_slots[wid].closing) return 0;
      // (| 4: the first closed by its person and put away, the app going on: win_put_away.h)
      int bits = win_state_bits_slot(&win_slots[wid]);
      return 8 | bits | (wid == 0 ? mb_win_put_away_bit(first_put_away, bits & 1) : 0);
    }
    // (whether what the frame under way presents is dropped, mb_host_present: built while its window is away)
    case 11:
      return !presenting;
    // (window `wid`'s input method owed, 12, or said, 13: @hostapi.ime_owed, frame_before_key)
    case 12:
    case 13:
      if (wid < 0 || wid >= MB_WINS || (wid > 0 && (!win_slot_live(&win_slots[wid]) || win_slots[wid].closing)))
        return 0;
      win_slots[wid].ime_owed = op == 12;
      return 1;
    // (the app run again: @hostapi.relaunch, win_life.h)
    case 14:
      return relaunch();
    // (whether surface `wid` is drawn composed: @hostapi.render_composed; a texture surface's the host composes, 1)
    case 17:
      if (wid < 0 || wid >= MB_WINS || !win_slot_live(&win_slots[wid])) return 0;
      if (win_slots[wid].is_embedded_texture) return 1;
      return mb_render_composed(wid);
    case 19:
      return (!embed_mode && !first_refused("window_overlay") && !looked_at_run() &&
              mb_render_dcomp() != NULL &&
              win_os_supports_exclude_from_capture() && win_overlay_exclusion_supported())
                 ? 1
                 : 0;
    default: return 0;
  }
}

void mb_host_window_set_frame(int32_t wid, double x, double y, double w, double h) {
  if (win_slot_is_overlay(wid)) return;
  // (the first's, said before it is made: put there as it is shown)
  if (wid == 0 && first_held() && isfinite(x) && isfinite(y) && isfinite(w) && isfinite(h) && w > 0 && h > 0) {
    first_frame_box[0] = x, first_frame_box[1] = y, first_frame_box[2] = w, first_frame_box[3] = h;
    mb_first_said_put(&first_said, MB_SAID_FRAME);
    return;
  }
  if (wid < 0 || wid >= MB_WINS || !win_slots[wid].h || win_slots[wid].closing) return;
  if (!isfinite(x) || !isfinite(y) || !isfinite(w) || !isfinite(h) || w <= 0 || h <= 0) return;
  WinSlot *s = &win_slots[wid];
  double k = panel_dip_scale(s->h, s->panel, x, y);
  int px = (int)lround(x * k), py = (int)lround(y * k);
  int pw = (int)lround(w * k), ph = (int)lround(h * k);
  int top = win_effective_level(s) > 0;
  HWND z = top ? HWND_TOPMOST : NULL;
  UINT flags = SWP_NOACTIVATE | (top ? 0 : SWP_NOZORDER);
  SetWindowPos(s->h, z, px, py, pw, ph, flags);
  s->want_frame = 1;
}

static HMONITOR win_monitor_at_cursor(void) {
  POINT pt = {0, 0};
  if (GetCursorPos(&pt)) {
    HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    if (mon) return mon;
  }
  return hwnd ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST)
              : MonitorFromPoint((POINT){0, 0}, MONITOR_DEFAULTTOPRIMARY);
}

static int32_t win_monitor_bounds_of(HMONITOR mon, int work_area, double *out4) {
  if (!mon || !out4) return 0;
  MONITORINFO mi;
  memset(&mi, 0, sizeof mi);
  mi.cbSize = sizeof mi;
  if (!GetMonitorInfoW(mon, &mi)) return 0;
  double k = monitor_scale(mon);
  if (k <= 0.0) k = 1.0;
  RECT r = work_area ? mi.rcWork : mi.rcMonitor;
  out4[0] = (double)r.left / k;
  out4[1] = (double)r.top / k;
  out4[2] = (double)(r.right - r.left) / k;
  out4[3] = (double)(r.bottom - r.top) / k;
  return 1;
}

static int32_t win_monitor_bounds(int32_t wid, int work_area, double *out4) {
  if (wid < 0 || wid >= MB_WINS || !out4) return 0;
  if (wid > 0 && !win_slots[wid].h) return 0;
  if (wid == 0 && first_refused("the monitor the window is on")) return 0;
  HWND ref = win_slots[wid].h ? win_slots[wid].h : hwnd;
  HMONITOR mon = ref ? MonitorFromWindow(ref, MONITOR_DEFAULTTONEAREST)
                     : MonitorFromPoint((POINT){0, 0}, MONITOR_DEFAULTTOPRIMARY);
  return win_monitor_bounds_of(mon, work_area, out4);
}

int32_t mb_host_screen_work_area(int32_t wid, double *out4) {
  return win_monitor_bounds(wid, 1, out4);
}

int32_t mb_host_screen_full_bounds(int32_t wid, double *out4) {
  return win_monitor_bounds(wid, 0, out4);
}

int32_t mb_host_screen_work_area_at_cursor(double *out4) {
  return win_monitor_bounds_of(win_monitor_at_cursor(), 1, out4);
}

int32_t mb_host_screen_full_bounds_at_cursor(double *out4) {
  return win_monitor_bounds_of(win_monitor_at_cursor(), 0, out4);
}

void mb_host_window_set_level(int32_t wid, int32_t level) {
  if (win_slot_is_overlay(wid)) return;
  // (the first's, said before it is made: put as it is, before it is shown)
  if (wid == 0 && first_held() && level >= 0 && level <= 3) {
    first_level_said = level;
    mb_first_said_put(&first_said, MB_SAID_LEVEL);
    return;
  }
  if (wid < 0 || wid >= MB_WINS || level < 0 || level > 3 || !win_slots[wid].h || win_slots[wid].closing) return;
  WinSlot *s = &win_slots[wid];
  s->desired_level = level;
  win_apply_slot_level(s);
}

void mb_host_window_set_ignores_mouse(int32_t wid, int32_t ignores) {
  if (win_slot_is_overlay(wid)) return;
  // (the first's, said before it is made: put as it is, before it is shown)
  if (wid == 0 && first_held()) {
    first_ignores_said = ignores ? 1 : 0;
    mb_first_said_put(&first_said, MB_SAID_IGNORES_MOUSE);
    return;
  }
  if (wid < 0 || wid >= MB_WINS || !win_slots[wid].h || win_slots[wid].closing) return;
  WinSlot *s = &win_slots[wid];
  if ((GetWindowLongW(s->h, GWL_STYLE) & WS_CHILD) != 0) return;
  s->ignores_mouse = ignores ? 1 : 0;
  win_hit_rects_refresh_slot(s);
  (void)win_sync_raw_mouse();
}

// Window `wid` kept out of what is captured of the screen, or let be captured again (@hostapi.window_set_exclude_from_
// capture: as window_open_id's "excludeFromCapture", at any time): its display affinity WDA_EXCLUDEFROMCAPTURE
// (Windows 10 2004 on), or WDA_NONE. Whether the system took it; 0 for an embedded (WS_CHILD) window or none. The
// first's, said before it is made: kept and put before it is shown (1: as said).
#ifndef WDA_NONE
#define WDA_NONE 0x00000000u
#endif
static int win_apply_ignores_mouse_cb(void *ctx) {
  return win_apply_ignores_mouse((WinSlot *)ctx);
}

// Puts the slot's capture state (`s->exclude_capture`) on its window: the one place that reads the retry's trace.
// The slot follows what the system accepted: on a refusal it goes back to `state_on_refusal`. Returns 1 only when
// the system holds the state and the click-through style is in place (`mb_win_capture_complete`); says on stderr
// what failed otherwise.
static int win_sync_exclude_capture(WinSlot *s, int force_set, int state_on_refusal) {
  if (!s || !s->h || s->syncing_exclude_capture) return 0;
  const int want = s->exclude_capture ? 1 : 0;
  const DWORD want_aff = want ? WDA_EXCLUDEFROMCAPTURE : WDA_NONE;
  MbWinCaptureAffinityTrace tr;
  ZeroMemory(&tr, sizeof tr);
  s->syncing_exclude_capture = 1;
  int allow_strip = (s->layered_by_ignores && s->no_redir) ? 1 : 0;
  mb_win_set_exclude_from_capture_retry(s->h, want, allow_strip, force_set, win_apply_ignores_mouse_cb, s, &tr);
  s->syncing_exclude_capture = 0;
  if (!tr.accepted) {
    s->exclude_capture = state_on_refusal ? 1 : 0;
    fprintf(stderr, "window: its capture could not be %s (%s: %lu)\n", want ? "kept out" : "let in",
            tr.refused_at ? tr.refused_at : "?", (unsigned long)tr.refused_err);
  }
  if (mb_win_capture_style_lost(&tr)) {
    fprintf(stderr,
            "window: the click-through style could not be put back after the capture retry (had 0x%x, now 0x%x)%s\n",
            (unsigned)tr.stripped_bits, (unsigned)tr.click_bits_after,
            tr.accepted ? "; the capture change itself was accepted" : "");
  }
  if (tr.accepted && tr.readback_ok && tr.readback_aff != want_aff) {
    fprintf(stderr, "window: the capture change was accepted, but reads back as 0x%lx (asked 0x%lx)\n",
            (unsigned long)tr.readback_aff, (unsigned long)want_aff);
  }
  return mb_win_capture_complete(&tr);
}

int32_t mb_host_window_set_exclude_from_capture(int32_t wid, int32_t exclude) {
  if (win_slot_is_overlay(wid)) return 0;
  if (wid == 0 && first_held()) {
    first_exclude_capture_said = exclude ? 1 : 0;
    mb_first_said_put(&first_said, MB_SAID_EXCLUDE_CAPTURE);
    return 1;
  }
  if (wid < 0 || wid >= MB_WINS || !win_slots[wid].h || win_slots[wid].closing) return 0;
  WinSlot *s = &win_slots[wid];
  if ((GetWindowLongW(s->h, GWL_STYLE) & WS_CHILD) != 0) return 0;
  if (s->syncing_exclude_capture) {
    fprintf(stderr, "window: capture exclusion change rejected while sync is already in progress\n");
    return 0;
  }
  int prev = s->exclude_capture;
  s->exclude_capture = exclude ? 1 : 0;
  return win_sync_exclude_capture(s, 1, prev);
}

void mb_host_window_set_hit_rects(int32_t wid, const double *rects, int32_t count) {
  if (win_slot_is_overlay(wid)) return;
  if (wid == 0 && first_held()) {
    free(first_hit_rects_said);
    first_hit_rects_said = NULL;
    first_hit_rects_count = 0;
    if (rects && count > 0 && count <= INT_MAX / 4) {
      size_t bytes = (size_t)count * 4 * sizeof(double);
      first_hit_rects_said = (double *)malloc(bytes);
      if (first_hit_rects_said) {
        memcpy(first_hit_rects_said, rects, bytes);
        first_hit_rects_count = count;
      }
    }
    mb_first_said_put(&first_said, MB_SAID_HIT_RECTS);
    return;
  }
  if (wid < 0 || wid >= MB_WINS || !win_slots[wid].h || win_slots[wid].closing) return;
  WinSlot *s = &win_slots[wid];
  if (s->is_embedded_child || (GetWindowLongW(s->h, GWL_STYLE) & WS_CHILD) != 0) {
    (void)mb_hit_rects_set(&s->hit_rects, rects, count);
    return;
  }
  (void)mb_hit_rects_set(&s->hit_rects, rects, count);
  win_hit_rects_refresh_slot(s);
  (void)win_sync_raw_mouse();
}

typedef void *(WINAPI *mb_get_thread_dpi_ctx_fn)(void);
typedef void *(WINAPI *mb_set_thread_dpi_ctx_fn)(void *);

typedef struct WinDisplayCaptureJob {
  int32_t req_id;
  int32_t layer_id;
  int32_t sx;
  int32_t sy;
  int32_t sw;
  int32_t sh;
  int32_t dw;
  int32_t dh;
  void *dpi_ctx;
  mb_set_thread_dpi_ctx_fn set_thread_dpi_ctx;
  uint8_t *bgra;
} WinDisplayCaptureJob;

static mb_capture_inflight win_captures;
static int win_captures_inited;

static void win_display_capture_on_layer_destroy(int32_t layer_id) {
  mb_capture_layer_destroyed(layer_id);
  if (win_captures_inited) mb_capture_inflight_cancel_layer(&win_captures, layer_id);
}

static void win_capture_init(void) {
  if (!win_captures_inited) {
    mb_capture_inflight_reset(&win_captures);
    mb_render_set_layer_destroy_hook(win_display_capture_on_layer_destroy);
    win_captures_inited = 1;
  }
}

static int64_t win_qpc_us(LARGE_INTEGER t0, LARGE_INTEGER t1, LARGE_INTEGER freq) {
  if (freq.QuadPart <= 0) return 0;
  return (int64_t)((t1.QuadPart - t0.QuadPart) * 1000000LL / freq.QuadPart);
}

void mb_host_display_capture_stream_prewarm(void) {
  (void)mb_capture_wgc_supported();
}

int32_t mb_host_display_capture_stream_supported(void) {
  if (first_refused("a display capture stream") || looked_at_run()) return 0;
  LARGE_INTEGER freq = {0}, t_start = {0}, t_a = {0}, t_b = {0};
  QueryPerformanceFrequency(&freq);
  QueryPerformanceCounter(&t_start);
  t_a = t_start;
  if (!mb_host_layer_supported()) return 0;
  QueryPerformanceCounter(&t_b);
  int64_t layer_us = win_qpc_us(t_a, t_b, freq);
  t_a = t_b;
  if (!win_os_supports_exclude_from_capture()) return 0;
  QueryPerformanceCounter(&t_b);
  int64_t os_us = win_qpc_us(t_a, t_b, freq);
  MbWgcSupportedTrace tr = {0};
  int32_t res = mb_capture_wgc_supported_traced(&tr) ? 1 : 0;
  if (tr.ran || tr.waited) {
    LARGE_INTEGER t_end = {0};
    QueryPerformanceCounter(&t_end);
    int64_t total_us = win_qpc_us(t_start, t_end, freq);
    const wchar_t *v = mb_win_env(L"INVAR_LOG_CAPTURE_QUERY");
    int force_log = (v && *v && *v != L'0') ? 1 : 0;
    if (total_us >= 100000 || force_log) {
      if (tr.ran) {
        char is_sup_buf[64];
        char ro_uninit_buf[32];
        if (tr.did_is_supported) {
          snprintf(is_sup_buf, sizeof(is_sup_buf), "%lldus hr=0x%08lx",
                   (long long)tr.is_supported_us, (unsigned long)tr.is_supported_hr);
        } else {
          snprintf(is_sup_buf, sizeof(is_sup_buf), "skipped");
        }
        if (tr.did_ro_uninit) {
          snprintf(ro_uninit_buf, sizeof(ro_uninit_buf), "%lldus", (long long)tr.ro_uninit_us);
        } else {
          snprintf(ro_uninit_buf, sizeof(ro_uninit_buf), "skipped");
        }
        fprintf(stderr,
                "window: the display capture support check took %lld ms on the calling thread "
                "(layer=%lldus os=%lldus ro_init=%lldus hr=0x%08lx factory=%lldus hr=0x%08lx "
                "is_supported=%s release=%lldus ro_uninit=%s)\n",
                (long long)(total_us / 1000), (long long)layer_us, (long long)os_us,
                (long long)tr.ro_init_us, (unsigned long)tr.ro_init_hr,
                (long long)tr.factory_us, (unsigned long)tr.factory_hr,
                is_sup_buf, (long long)tr.release_us, ro_uninit_buf);
      } else {
        fprintf(stderr,
                "window: the display capture support query took %lld ms; the check itself was run by another thread\n",
                (long long)(total_us / 1000));
      }
      fflush(stderr);
    }
  }
  return res;
}

// -1 selects the pointer's monitor once (standalone only). In embedded mode, wid must be a live
// embedded surface with a valid registered capture owner (`mb_embed_set_capture_owner`).
int32_t mb_host_display_capture_stream_start(int32_t wid, int32_t layer, int32_t fps, int32_t dim, int32_t mips) {
  if (!mb_host_display_capture_stream_supported()) {
    fprintf(stderr, "display capture: stream not started: unsupported\n");
    return 0;
  }
  if (wid < -1 || wid >= MB_WINS || layer <= 0 || fps <= 0 || dim < 0) {
    fprintf(stderr, "display capture: stream not started: bad arguments (wid=%d layer=%d fps=%d dim=%d)\n",
            wid, layer, fps, dim);
    return 0;
  }
  int surface_wid = 0;
  HWND h = NULL;
  DWORD owner_tid = 0;
  HMONITOR mon = NULL;
  if (embed_mode) {
    if (wid <= 0) {
      fprintf(stderr, "display capture: stream not started: embedded mode requires positive wid (got %d)\n", wid);
      return 0;
    }
    WinSlot *s = &win_slots[wid];
    if (!mb_win_capture_embed_surface_ok(win_slot_live(s), s->closing, s->is_embedded_child, s->is_embedded_texture)) {
      fprintf(stderr, "display capture: stream not started: embedded surface %d is not eligible\n", wid);
      return 0;
    }
    if (!mb_win_capture_owner_still_valid(s->capture_owner, s->capture_owner_tid)) {
      fprintf(stderr, "display capture: stream not started: embedded surface %d has no valid capture owner\n", wid);
      s->capture_owner = NULL;
      s->capture_owner_tid = 0;
      return 0;
    }
    surface_wid = wid;
    h = s->capture_owner;
    owner_tid = s->capture_owner_tid;
    mon = MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST);
  } else {
    int owner = wid < 0 ? win_active : wid;
    if (owner < 0 || owner >= MB_WINS || (owner && !win_slot_open(owner))) {
      fprintf(stderr, "display capture: stream not started: window %d is not open\n", owner);
      return 0;
    }
    surface_wid = owner;
    h = win_slots[owner].h;
    if (!h) {
      fprintf(stderr, "display capture: stream not started: window %d has no HWND\n", owner);
      return 0;
    }
    mon = wid < 0 ? win_monitor_at_cursor() : MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST);
  }
  if (!mon) {
    fprintf(stderr, "display capture: stream not started: no monitor for window %d\n", surface_wid);
    return 0;
  }
  win_capture_init();
  for (int i = 0; i < MB_CAPTURE_MAX_INFLIGHT; ++i) {
    mb_capture_slot *slot = &win_captures.slots[i];
    if (slot->active && !slot->cancelled && slot->layer_id == layer) {
      fprintf(stderr, "display capture: stream not started: layer %d already has an active capture\n", layer);
      return 0;
    }
  }
  return mb_capture_start_ex(surface_wid, h, owner_tid, mon, layer, fps, dim, mips);
}

static void win_display_capture_finish(void *arg) {
  WinDisplayCaptureJob *job = (WinDisplayCaptureJob *)arg;
  if (!job) return;
  int32_t slot_lid = 0;
  int live = mb_capture_inflight_finish(&win_captures, job->req_id, &slot_lid);
  int uploaded = 0;
  if (live && job->bgra && job->dw > 0 && job->dh > 0) {
    uploaded = mb_render_layer_upload_bgra(job->layer_id, job->dw, job->dh, job->bgra, job->dw * 4);
  }
  free(job->bgra);
  char buf[160];
  int n = snprintf(buf, sizeof buf,
                   "{\"display_capture\":{\"id\":%d,\"layer\":%d,\"ok\":%s,\"w\":%d,\"h\":%d}}",
                   job->req_id, job->layer_id, uploaded ? "true" : "false",
                   uploaded ? job->dw : 0, uploaded ? job->dh : 0);
  if (n > 0 && (size_t)n < sizeof buf) mb_post("system", buf, (size_t)n, NULL, 0);
  free(job);
}

static DWORD WINAPI win_display_capture_thread(LPVOID param) {
  WinDisplayCaptureJob *job = (WinDisplayCaptureJob *)param;
  if (!job) return 0;
  // Inherit the UI thread's DPI awareness context so GetDC(NULL)/BitBlt uses the same physical
  // coordinates as MonitorFromWindow/GetMonitorInfoW even when embedded without process-wide DPI awareness.
  if (job->dpi_ctx && job->set_thread_dpi_ctx) job->set_thread_dpi_ctx(job->dpi_ctx);
  HDC screen_dc = GetDC(NULL);
  HDC mem_dc = screen_dc ? CreateCompatibleDC(screen_dc) : NULL;
  BITMAPINFO bmi;
  memset(&bmi, 0, sizeof bmi);
  bmi.bmiHeader.biSize = sizeof bmi.bmiHeader;
  bmi.bmiHeader.biWidth = job->sw;
  bmi.bmiHeader.biHeight = -job->sh;  // top-down BGRA32 DIB
  bmi.bmiHeader.biPlanes = 1;
  bmi.bmiHeader.biBitCount = 32;
  bmi.bmiHeader.biCompression = BI_RGB;
  void *dib_bits = NULL;
  HBITMAP dib = mem_dc ? CreateDIBSection(mem_dc, &bmi, DIB_RGB_COLORS, &dib_bits, NULL, 0) : NULL;
  if (screen_dc && mem_dc && dib && dib_bits) {
    HGDIOBJ old = SelectObject(mem_dc, dib);
    if (BitBlt(mem_dc, 0, 0, job->sw, job->sh, screen_dc, job->sx, job->sy, SRCCOPY | CAPTUREBLT)) {
      size_t out_bytes = (size_t)job->dw * (size_t)job->dh * 4u;
      uint8_t *out = (uint8_t *)malloc(out_bytes);
      if (out) {
        if (job->dw == job->sw && job->dh == job->sh) {
          memcpy(out, dib_bits, out_bytes);
          mb_capture_force_opaque_bgra(out, job->dw, job->dh, job->dw * 4);
          job->bgra = out;
        } else if (mb_capture_downscale_bgra_box((const uint8_t *)dib_bits, job->sw, job->sh, job->sw * 4,
                                                 out, job->dw, job->dh, job->dw * 4)) {
          job->bgra = out;
        } else {
          free(out);
        }
      }
    }
    SelectObject(mem_dc, old);
  }
  if (dib) DeleteObject(dib);
  if (mem_dc) DeleteDC(mem_dc);
  if (screen_dc) ReleaseDC(NULL, screen_dc);
  if (!mb_app_call(win_display_capture_finish, job)) {
    free(job->bgra);
    free(job);
  }
  return 0;
}

static int32_t win_display_capture_monitor(HMONITOR mon, int32_t layer_id, int32_t max_dim) {
  if (!mon || layer_id <= 0 || max_dim < 0) return 0;
  if (looked_at_run() || invar_getenv("INVAR_SCRIPT") || invar_getenv("INVAR_DRIVE") || invar_getenv("INVAR_DRIVE_B64")) return 0;
  if (!hwnd || !mb_host_layer_supported()) return 0;
  MONITORINFO mi;
  memset(&mi, 0, sizeof mi);
  mi.cbSize = sizeof mi;
  if (!GetMonitorInfoW(mon, &mi)) return 0;
  int32_t sw = (int32_t)(mi.rcMonitor.right - mi.rcMonitor.left);
  int32_t sh = (int32_t)(mi.rcMonitor.bottom - mi.rcMonitor.top);
  if (sw <= 0 || sh <= 0 || sw > 16384 || sh > 16384) return 0;
  int32_t dw = 0, dh = 0;
  if (!mb_capture_fit_dims(sw, sh, max_dim, &dw, &dh)) return 0;

  if (mb_capture_streaming(layer_id)) return 0;
  win_capture_init();
  int32_t req_id = mb_capture_inflight_begin(&win_captures, layer_id);
  if (req_id <= 0) return 0;

  WinDisplayCaptureJob *job = (WinDisplayCaptureJob *)calloc(1, sizeof *job);
  if (!job) {
    int32_t drop = 0;
    (void)mb_capture_inflight_finish(&win_captures, req_id, &drop);
    return 0;
  }
  static int dpi_api_loaded;
  static mb_get_thread_dpi_ctx_fn get_thread_dpi_ctx;
  static mb_set_thread_dpi_ctx_fn set_thread_dpi_ctx;
  if (!dpi_api_loaded) {
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (u32) {
      get_thread_dpi_ctx = (mb_get_thread_dpi_ctx_fn)(void *)GetProcAddress(u32, "GetThreadDpiAwarenessContext");
      set_thread_dpi_ctx = (mb_set_thread_dpi_ctx_fn)(void *)GetProcAddress(u32, "SetThreadDpiAwarenessContext");
    }
    dpi_api_loaded = 1;
  }
  job->req_id = req_id;
  job->layer_id = layer_id;
  job->sx = (int32_t)mi.rcMonitor.left;
  job->sy = (int32_t)mi.rcMonitor.top;
  job->sw = sw;
  job->sh = sh;
  job->dw = dw;
  job->dh = dh;
  job->dpi_ctx = get_thread_dpi_ctx ? get_thread_dpi_ctx() : NULL;
  job->set_thread_dpi_ctx = set_thread_dpi_ctx;
  HANDLE th = CreateThread(NULL, 0, win_display_capture_thread, job, 0, NULL);
  if (!th) {
    int32_t drop = 0;
    (void)mb_capture_inflight_finish(&win_captures, req_id, &drop);
    free(job);
    return 0;
  }
  CloseHandle(th);
  return req_id;
}

int32_t mb_host_display_capture(int32_t wid, int32_t layer_id, int32_t max_dim) {
  if (wid < 0 || wid >= MB_WINS || layer_id <= 0 || max_dim < 0) return 0;
  if (wid > 0 && !win_slot_open(wid)) return 0;
  if (wid == 0 && first_refused("the monitor the window is on")) return 0;
  HWND ref = win_slots[wid].h ? win_slots[wid].h : hwnd;
  HMONITOR mon = ref ? MonitorFromWindow(ref, MONITOR_DEFAULTTONEAREST)
                     : MonitorFromPoint((POINT){0, 0}, MONITOR_DEFAULTTOPRIMARY);
  return win_display_capture_monitor(mon, layer_id, max_dim);
}

int32_t mb_host_display_capture_at_cursor(int32_t layer_id, int32_t max_dim) {
  if (layer_id <= 0 || max_dim < 0) return 0;
  // (drawn by the first window's renderer: none before it is made)
  if (first_refused("a capture of the display")) return 0;
  return win_display_capture_monitor(win_monitor_at_cursor(), layer_id, max_dim);
}

void mb_host_window_set_visible(int32_t wid, int32_t visible) {
  if (win_slot_is_overlay(wid)) return;
  if (wid == 0) {
    if (visible) mb_host_window_show();
    else mb_host_window_hide();
    return;
  }
  // (one being closed neither shown again nor given the keys, its restore_fg kept: win_slot_open)
  WinSlot *s = win_slot_open(wid);
  if (!s) return;
  if (!visible) {
    s->hidden_by_app = 1;
    mb_non_mod_keys_clear(&s->phys_non_mod_keys);
    win_restore_external_fg(s);
    ShowWindow(s->h, SW_HIDE);
    win_rehide_release(s);
    win_apply_ignores_mouse(s);
    (void)win_sync_raw_mouse();
    tell_state();
    return;
  }
  s->hidden_by_app = 0;
  s->occluded = 0;
  win_reshow_hold(s);
  // (an activating panel's level waiting for win_front_panel, as op 9's)
  int waits = !s->no_activate && win_level_waits(s);
  if ((s->desired_level > 0 || s->step_down_on_resign || s->panel) && !waits) win_apply_slot_level(s);
  if (s->panel || s->no_activate) {
    if (s->no_activate) {
      ShowWindow(s->h, SW_SHOWNOACTIVATE);
    } else {
      win_front_panel(s, 0);
    }
  } else {
    ShowWindow(s->h, IsIconic(s->h) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(s->h);
  }
  // (shown: its clicks taken again where it takes them, whether it has click regions or none)
  win_hit_rects_refresh_slot(s);
  (void)win_sync_raw_mouse();
  s->want_frame = 1;
  win_occlusion_schedule_check();
  tell_state();
}

double mb_app_scale(void) { return ws->scale; }

double mb_app_scale_for(int wid) {
  if (wid >= 0 && wid < MB_WINS && win_slots[wid].scale > 0) return win_slots[wid].scale;
  return ws->scale > 0 ? ws->scale : 1.0;
}

// Scripted, driven, benched, recorded, or shot-taking runs stay unpaced so every frame advances deterministically.
static int looked_at_run(void) {
  static int cached = -1;
  if (cached >= 0) return cached;
  cached = (script || shot_dir || invar_getenv("INVAR_SCRIPT") || invar_getenv("INVAR_DRIVE") || invar_getenv("INVAR_DRIVE_B64") ||
            invar_getenv("INVAR_BENCH") || invar_getenv("INVAR_SHOT_DIR") || invar_getenv("INVAR_WIN") || invar_getenv("INVAR_RECORD"))
               ? 1
               : 0;
  return cached;
}
int mb_win_looked_at_run(void) { return looked_at_run(); }

// A frame for what moves on by the clock that needs fewer (@hostapi.frames_paced): scheduled on this window's
// vblank grid via high-resolution waitable timer when display timing is available, else drawn on the next beat.
// On pre-Win10-1803 where high-resolution waitable timers are unavailable, hz <= 30 falls back to system ms sleep.
void mb_host_frames_paced(double hz) {
  if (ws->want_frame) return;
  if (win_slot_away(ws)) {
    ws->deferred_frame = 1;
    return;
  }
  if (looked_at_run() || building_for < 0.0 ||
      mb_win_embed_should_skip_paced(embed_mode, mb_win_embed_host_pump_active(&embed_sched), wake_timer != NULL,
                                     hz)) {
    ws->want_frame = 1;
    return;
  }
  double vblank_ms, refresh_ms = mb_render_beat_ms(&vblank_ms);
  if (refresh_ms <= 0.0) {
    double fb_ms = mb_win_paced_fallback_ms(hz);
    if (fb_ms > 0.0) {
      double target = building_for + fb_ms;
      if (ws->paced_at < 0.0 || target < ws->paced_at) {
        ws->paced_at = target;
        ws->paced_margin = 0.0;
      }
    } else {
      ws->want_frame = 1;
    }
    return;
  }
  double period_ms = refresh_ms * (double)mb_frame_beats();
  double top_hz = period_ms > 0.0 ? 1000.0 / period_ms : 0.0;
  int every = mb_frame_pace_every(top_hz, hz);
  if (every <= 1) {
    ws->want_frame = 1;
    return;
  }
  double target = mb_frame_pace_grid_target_ms(building_for, period_ms, every, 1, vblank_ms, refresh_ms);
  if (target < 0.0) {
    ws->want_frame = 1;
    return;
  }
  if (ws->paced_at < 0.0 || target < ws->paced_at) {
    ws->paced_at = target;
    ws->paced_margin = mb_frame_pace_timer_margin_ms(refresh_ms);
  }
}

void mb_host_wake_after(double ms) {
  if (!isfinite(ms)) return;
  if (ms < 0.0) ms = 0.0;
  double base = building_for >= 0.0 ? building_for : mb_now_ms();
  double t = base + ms;
  double was = mb_wake_slots_next(&wakes);
  // (the window in place's, else, the first not made yet, the run's own)
  // (the window in place's where it is one open (not the first held back, not an embedded run's window 0, which has
  // no view, not one closing), else the run's own: met, every open window's frame asked)
  int slot = (win_active >= 0 && win_active < MB_WINS && !(embed_mode && win_active == 0) &&
              win_slot_live(&win_slots[win_active]) && !win_slots[win_active].closing)
                 ? win_active
                 : MB_WAKE_LOOSE;
  mb_wake_slots_ask(&wakes, slot, t);
  if (isfinite(t) && (was < 0.0 || t < was)) {
    if (embed_mode && embed_msg_hwnd) {
      if (ms <= 0.0) {
        embed_schedule_wake();
      } else {
        embed_sync_timer(0);
      }
    }
  }
}

// (the frame as the app gave it, its groups' headers drawn out by the renderer as it takes it: groups.h)
// A frame begun on buffer generation `frame_bg` whose buffer a trim took since (win_reveal.h mb_win_frame_lost). The
// generations compared first: whether the window is away (GetClientRect and the rest) asked only of a frame lost.
static int win_frame_lost(WinSlot *s, uint64_t frame_bg) {
  if (s->buf_gen == frame_bg) return 0;
  return mb_win_frame_lost(s->buf_gen, frame_bg, win_slot_away(s), &s->want_frame, &s->deferred_frame);
}

void mb_host_present(float *buf, int32_t count, double r, double g, double b) {
  // Always exit active-paint mode and flush deferred subpixel prewarm even when the window is hidden/minimized.
  mb_text_flush_ahead();
  // (the parts of a present told only of this frame's, never the one before's where this one is not presented:
  // mb_host_present_stages)
  mb_render_clear_present_stages();
  // (a frame built while the window is not shown: nothing of it on the screen; nor one of a window the app closed in
  // its own frame, its tree let go of, out of sight: no present, no beat owed for it)
  if (!presenting || ws->closing) return;
  int orig_wid = win_active;
  uint64_t orig_gen = win_slots[orig_wid].live_gen;
  // (its buffer taken by a trim since the frame began, the app hiding or minimizing the window in it: not presented,
  // win_reveal.h)
  uint64_t frame_bg = ws->frame_buf_gen;
  if (win_frame_lost(ws, frame_bg)) return;
  win_bg_set(ws, r, g, b);
  // (a window held whose frame this is: shown once the compositor has it, held_shown_now)
  int must_present = ws->present_now
                         ? 2
                         : mb_win_must_present(ws->held, orig_wid == 0, win0_reveal, window_to_show, window_shown);
  // (the host's receipt this frame was begun with, still asked: the frame presented even if it is the one shown)
  int receipt_surface = mb_receipt_win_surface(ws->is_embedded_child, ws->is_embedded_texture);
  uint64_t receipt = receipt_surface ? mb_receipt_frame_ticket(&ws->receipt) : 0;
  if (receipt || ws->present_now) mb_render_present_unskipped_next();
  int presented = mb_render_present_opts(buf, count, r, g, b, must_present);
  // (refused for the device or compositor being busy, its next try asked by the renderer: win_reveal.h)
  int backed_off = !presented && mb_render_present_backed_off(orig_wid);
  // (how long it still runs, read once now: the window's own deadline from here on, on the host's clock)
  double backoff_rem = backed_off ? mb_render_present_backoff_rem_ms(orig_wid) : 0.0;
  static int presented_first;
  if (presented && !presented_first && orig_wid == 0) {
    presented_first = 1;
    mb_start_mark("first frame presented");
  }
  // Guard against re-entrant detach/reopen inside the texture-ready callback so
  // bookkeeping is never written onto slot 0 or a newly created surface.
  if (orig_wid < 0 || orig_wid >= MB_WINS ||
      win_slots[orig_wid].live_gen != orig_gen ||
      (orig_wid != 0 && !win_slot_live(&win_slots[orig_wid]))) {
    return;
  }
  WinSlot *orig_ws = &win_slots[orig_wid];
  // (trimmed while it was presented: the texture-ready callback hiding it; nothing of it counted)
  if (win_frame_lost(orig_ws, frame_bg)) return;
  if (orig_ws->present_now && presented) orig_ws->present_now_ok = 1;
  mb_win_on_present_result_ex(must_present, presented, backed_off, backoff_rem, mb_render_last_presented(orig_wid),
                              orig_wid == 0, mb_render_pictures_missing(), orig_ws->frame_w, orig_ws->frame_h,
                              mb_now_ms(), &orig_ws->held, &win0_reveal, &orig_ws->submitted_this,
                              &orig_ws->presented_this, &orig_ws->present_retries, &orig_ws->want_frame,
                              &orig_ws->paced_at, &orig_ws->paced_margin, &orig_ws->present_backoff_until);
  mb_win_trim_on_present(presented, &orig_ws->trimmed);
  // (this present's own result: on the screen, not occluded; the ticket not withdrawn or replaced meanwhile)
  int occluded = 0;
  int act = orig_ws->closing ? MB_RECEIPT_NONE
                             : mb_receipt_after_present(&orig_ws->receipt, receipt, presented,
                                                        presented && mb_render_last_presented(orig_wid) &&
                                                            !win_slot_away(orig_ws),
                                                        must_present, &occluded);
  if (receipt && act != MB_RECEIPT_NONE) orig_ws->receipt_occluded = occluded;
  if (act == MB_RECEIPT_DUE) {
    orig_ws->receipt_retry_at = 0.0;
    presented_post();
  } else if (act == MB_RECEIPT_RETRY) {
    // (not presented, or presented occluded: what a frame not on the screen asks of nothing else, the receipt asks
    // once more a back-off on (win_reveal.h's, as a must_present frame's): a static surface with nothing else to draw
    // is drawn again, not at each beat; an occluded one is drawn again only once it would be shown)
    // (its own deadline, never the frames' pacing: a beat the app asked keeps its time)
    double at = mb_now_ms() + MB_WIN_RETRY_BACKOFF_MS;
    if (orig_ws->receipt_retry_at <= 0.0 || at < orig_ws->receipt_retry_at) orig_ws->receipt_retry_at = at;
    // (the embed timer set to it: woken by the tick this frame is in as it ends, else now)
    if (embed_mode) embed_schedule_wake();
  }
  // (a held window's frame that lets it be uncloaked: whether the compositor took it, or it was occluded)
  if (must_present && presented && win_fg_trace()) {
    fprintf(stderr, "invar-fg reveal wid=%d composed=%d\n", orig_wid, mb_render_last_presented(orig_wid));
    fflush(stderr);
  }
}

void mb_host_set_ime(int32_t active, double x, double y, double w, double h, moonbit_string_t text,
                     int32_t a, int32_t b) {
  int was = ws->ime_active;
  ws->ime_active = active != 0;
  ws->caret[0] = x;
  ws->caret[1] = y;
  ws->caret[2] = w;
  ws->caret[3] = h;
  int recover_focus = ws->ime_active && (!was || ws->ime_focus_recovery_pending);
  int recovery_pending = ws->ime_focus_recovery_pending;
  ws->ime_focus_recovery_pending = 0;
  if (recover_focus && ws->h && GetForegroundWindow() == GetAncestor(ws->h, GA_ROOT) && win_may_focus(ws)) {
    GUITHREADINFO gi;
    memset(&gi, 0, sizeof gi);
    gi.cbSize = sizeof gi;
    HWND focus_hwnd = (GetGUIThreadInfo(0, &gi) && gi.hwndFocus) ? gi.hwndFocus : NULL;
    int is_child = focus_hwnd && IsChild(ws->h, focus_hwnd);
    int web_owns = is_child && mb_web_owns_focus(win_active, focus_hwnd);
    if (mb_win_ime_should_steal_focus(ws->ime_active, was, recovery_pending, 1, 1, ws->h, focus_hwnd, is_child,
                                      web_owns)) {
      SetFocus(ws->h);
    }
  }
  HWND focused = GetFocus();
  // (the caret made, and made again as tall as the line is now, where it is placed: ime_place)
  if (mb_win_ime_should_destroy_caret(ws->ime_active, was, ws->h, focused)) {
    DestroyCaret();
    ws->caret_px = 0;
  }
  // (the input method given or taken by the field's kind too: mb_host_ime_action, said just before this)
  ime_sync();
  if (!ws->ime_active) ws->marked_len = 0;
  ime_place();
}

// no floating text menu of the system's here (the field's own keys and shortcuts do what it would)
void mb_host_text_menu(int32_t shown, double x, double y, double w, double h, int32_t can) {
  (void)shown, (void)x, (void)y, (void)w, (void)h, (void)can;
}

// the app's own items of a floating text menu (@hostapi.text_menu_own): no such menu here
void mb_host_text_menu_own(moonbit_string_t words) { (void)words; }

// no menu bar of the app's here
void mb_host_edit_can(int32_t can) { (void)can; }
void mb_host_selected_text(moonbit_string_t text) { (void)text; }

// a DWORD put on the open clipboard in the format named so; 1 put there, 0 not
static int clipboard_dword(const WCHAR *format, DWORD v) {
  UINT f = RegisterClipboardFormatW(format);
  HGLOBAL h = f ? GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD)) : NULL;
  if (!h) return 0;
  DWORD *p = (DWORD *)GlobalLock(h);
  if (!p) {
    GlobalFree(h);
    return 0;
  }
  *p = v;
  GlobalUnlock(h);
  if (!SetClipboardData(f, h)) {
    GlobalFree(h);
    return 0;
  }
  return 1;
}

// `html` (UTF-8, a fragment) on the open clipboard as "HTML Format" (win_cf_html.h). 1: put there.
static int clipboard_html(const char *html) {
  UINT f = RegisterClipboardFormatW(L"HTML Format");
  HGLOBAL h = f ? win_cf_html_block(html) : NULL;
  if (!h) return 0;
  if (!SetClipboardData(f, h)) {
    GlobalFree(h);
    return 0;
  }
  return 1;
}

// Process-unique per-copy identity token written in a private registered clipboard format alongside a timed secret.
// Unlike GetClipboardSequenceNumber() (which Windows increments during CloseClipboard() when auto-synthesizing
// CF_TEXT/CF_OEMTEXT/CF_LOCALE from CF_UNICODETEXT), a private format survives format synthesis untouched and is
// guaranteed to be wiped by EmptyClipboard() on any subsequent copy (even of identical text).
typedef struct {
  uint64_t pid;
  uint64_t gen;
} secret_clip_token_t;
static UINT secret_token_fmt;
static uint64_t secret_token_gen;
static secret_clip_token_t secret_token;
static int secret_has_token;

static UINT ensure_secret_token_fmt(void) {
  if (!secret_token_fmt) secret_token_fmt = RegisterClipboardFormatW(L"dev.invar.SecretClipboardToken");
  return secret_token_fmt;
}

static int clipboard_put_secret_token(const secret_clip_token_t *tok) {
  UINT f = ensure_secret_token_fmt();
  HGLOBAL h = f ? GlobalAlloc(GMEM_MOVEABLE, sizeof(*tok)) : NULL;
  if (!h) return 0;
  void *p = GlobalLock(h);
  if (!p) {
    GlobalFree(h);
    return 0;
  }
  memcpy(p, tok, sizeof(*tok));
  GlobalUnlock(h);
  if (!SetClipboardData(f, h)) {
    GlobalFree(h);
    return 0;
  }
  return 1;
}

// words on the clipboard (and their HTML, where `html` is given: clipboard_html); a secret's kept out of the
// clipboard's history and of the cloud's (Win+V, its sync to the person's other devices: all three protection formats
// and, for timed secrets, the private identity token must succeed or the clipboard is emptied before closing so
// plaintext is never published unprotected or untrackable). 1: put there.
static int clipboard_words_html_token(moonbit_string_t s, int secret, const char *html, const secret_clip_token_t *tok) {
  int want_text = !html || Moonbit_array_length(s) > 0;
  int want_html = html && html[0] != 0;
  if (!want_text && !want_html) return 0;
  // other Windows programs expect CR LF
  // (the clipboard's owner, the first window: with none, what is put there is refused, EmptyClipboard's own remarks)
  if (first_refused("putting on the clipboard")) return 0;
  HGLOBAL h = want_text ? clipboard_utf16_crlf((const WCHAR *)s, Moonbit_array_length(s)) : NULL;
  if (want_text && !h) return 0;
  if (!OpenClipboard(hwnd)) {
    if (h) GlobalFree(h);
    return 0;
  }
  EmptyClipboard();
  int put_text = 1;
  if (want_text) {
    put_text = SetClipboardData(CF_UNICODETEXT, h) != NULL;
    if (!put_text) GlobalFree(h);
  }
  int put_secret = 1;
  if (put_text && secret) {
    put_secret =
        clipboard_dword(L"ExcludeClipboardContentFromMonitorProcessing", 0) &&
        clipboard_dword(L"CanIncludeInClipboardHistory", 0) &&
        clipboard_dword(L"CanUploadToCloudClipboard", 0) &&
        (!tok || clipboard_put_secret_token(tok));
    if (!put_secret) EmptyClipboard();
  }
  int put_html = 1;
  if (put_text && put_secret && want_html) put_html = clipboard_html(html);
  int ok = put_text && put_secret && put_html;
  CloseClipboard();
  if (ok && !tok) {
    secret_has_token = 0;
    if (secret_off_pending && hwnd) {
      KillTimer(hwnd, MB_SECRET_OFF_TIMER_ID);
      secret_off_pending = 0;
    }
  }
  return ok;
}

static int clipboard_words_html(moonbit_string_t s, int secret, const char *html) {
  return clipboard_words_html_token(s, secret, html, NULL);
}

static int clipboard_words(moonbit_string_t s, int secret) { return clipboard_words_html_token(s, secret, NULL, NULL); }

void mb_host_clipboard_set(moonbit_string_t s) { clipboard_words(s, 0); }

// The same, saying whether they were put there (@hostapi.clipboard_set_then): 0 where the clipboard could not be
// opened (another program holds it) or did not take them.
int32_t mb_host_clipboard_set_result(moonbit_string_t s) { return clipboard_words(s, 0) ? 1 : 0; }

// Words on the clipboard with their HTML (@hostapi.clipboard_set_html / clipboard_set_html_then): atomically as text
// and/or "HTML Format"; 1 put there, 0 not.
int32_t mb_host_clipboard_set_html_result(moonbit_string_t text, moonbit_string_t html) {
  if (Moonbit_array_length(text) == 0 && Moonbit_array_length(html) == 0) return 0;
  char *u = utf8_of((const WCHAR *)html, Moonbit_array_length(html));
  int put = u ? clipboard_words_html(text, 0, u) : 0;
  free(u);
  return put ? 1 : 0;
}

void mb_host_clipboard_set_html(moonbit_string_t text, moonbit_string_t html) {
  (void)mb_host_clipboard_set_html_result(text, html);
}

// the secret taken off, unless something else was copied since (at the app's end too: `quitting`, its window gone).
// Acquires OpenClipboard and verifies our private per-write token before calling EmptyClipboard, so neither
// CloseClipboard() format synthesis nor a concurrent copy can confuse ownership; if OpenClipboard fails while running,
// retains `secret_has_token` and arms a 250 ms retry timer on `hwnd`.
static void secret_off(int quitting) {
  if (!secret_has_token) {
    if (!quitting && secret_off_pending && hwnd) {
      KillTimer(hwnd, MB_SECRET_OFF_TIMER_ID);
      secret_off_pending = 0;
    }
    return;
  }
  if (!OpenClipboard(quitting ? NULL : hwnd)) {
    if (quitting) {
      secret_has_token = 0;
      secret_off_pending = 0;
    } else if (hwnd && !secret_off_pending) {
      if (SetTimer(hwnd, MB_SECRET_OFF_TIMER_ID, 250, NULL)) secret_off_pending = 1;
    }
    return;
  }
  UINT fmt = ensure_secret_token_fmt();
  HANDLE h = fmt ? GetClipboardData(fmt) : NULL;
  int ours = 0;
  if (h && GlobalSize(h) >= sizeof(secret_clip_token_t)) {
    const void *p = GlobalLock(h);
    if (p) {
      ours = memcmp(p, &secret_token, sizeof(secret_clip_token_t)) == 0;
      GlobalUnlock(h);
    }
  }
  secret_has_token = 0;
  if (ours) EmptyClipboard();
  CloseClipboard();
  if (!quitting && secret_off_pending && hwnd) {
    KillTimer(hwnd, MB_SECRET_OFF_TIMER_ID);
    secret_off_pending = 0;
  }
  fputs(ours ? "win: the secret copied taken off the clipboard\n" : "win: the secret copied left: something else copied since\n", stdout);
  fflush(stdout);
}
static void secret_off_at_end(void) { secret_off(1); }

// A secret on the clipboard (@hostapi.clipboard_set_secret / clipboard_set_secret_then): kept out of its history and
// the cloud's; one to be taken off (clear_ms: the app does it then, mb_host_clipboard_secret_off) taken off as the app
// ends before then. Retains any prior `secret_token` if OpenClipboard or writing fails. 1 put there, 0 not.
int32_t mb_host_clipboard_secret_result(moonbit_string_t s, double clear_ms) {
  static int at_end;
  secret_clip_token_t tok = {0, 0};
  const secret_clip_token_t *tok_ptr = NULL;
  if (clear_ms > 0) {
    tok.pid = (uint64_t)GetCurrentProcessId();
    tok.gen = ++secret_token_gen;
    tok_ptr = &tok;
  }
  if (!clipboard_words_html_token(s, 1, NULL, tok_ptr)) return 0;
  if (secret_off_pending && hwnd) {
    KillTimer(hwnd, MB_SECRET_OFF_TIMER_ID);
    secret_off_pending = 0;
  }
  if (clear_ms > 0) {
    secret_token = tok;
    secret_has_token = 1;
    if (!at_end) atexit(secret_off_at_end), at_end = 1;
  } else {
    secret_has_token = 0;
  }
  return 1;
}

void mb_host_clipboard_secret(moonbit_string_t s, double clear_ms) {
  (void)mb_host_clipboard_secret_result(s, clear_ms);
}

// The last secret copied taken off (@hostapi.clipboard_secret_off), unless something else was copied since.
void mb_host_clipboard_secret_off(void) { secret_off(0); }

#include "win_clipboard_files.h"

int32_t mb_host_clipboard_files_supported(void) { return 1; }
int64_t mb_host_clipboard_gen(void) { return (int64_t)GetClipboardSequenceNumber(); }

void *mb_host_clipboard_files_prepare(const char *paths) {
  HGLOBAL *block = (HGLOBAL *)malloc(sizeof(*block));
  if (!block) return NULL;
  *block = win_clip_drop(paths);
  if (*block) return block;
  free(block);
  return NULL;
}

void mb_host_clipboard_files_free(void *prepared) {
  HGLOBAL *block = (HGLOBAL *)prepared;
  if (*block) GlobalFree(*block);
  free(block);
}

int32_t mb_host_clipboard_files_publish(void *prepared, int64_t expected) {
  if (first_refused("putting files on the clipboard")) return 0;
  if (!win_publish_drop(hwnd, (HGLOBAL *)prepared, expected)) return 0;
  secret_has_token = 0;
  if (secret_off_pending) {
    KillTimer(hwnd, MB_SECRET_OFF_TIMER_ID);
    secret_off_pending = 0;
  }
  return 1;
}

// A picture on the clipboard (@hostapi.clipboard_set_image / clipboard_set_image_then): PNG bytes go straight under
// "PNG" with a bitmap copy (win_device.h clipboard_png); other WIC-decodable formats (JPEG, WebP, GIF, BMP, ...) are
// turned upright by EXIF orientation and put under both "PNG" and CF_DIB. Unreadable bytes are put nowhere. 1 put
// (the clipboard opened, emptied and at least one format taken), 0 not.
int32_t mb_host_clipboard_image_result(moonbit_bytes_t data) {
  int n = data ? Moonbit_array_length(data) : 0;
  if (n <= 0) return 0;
  static const unsigned char sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
  if (n >= 8 && memcmp(data, sig, 8) == 0) return clipboard_png(data, (size_t)n) ? 1 : 0;
  HGLOBAL h = NULL, dib = NULL;
  if (!mb_clipboard_image_prepare(data, (size_t)n, &h, &dib)) return 0;
  UINT f = h ? RegisterClipboardFormatW(L"PNG") : 0;
  return clipboard_put_image(f, h, dib) ? 1 : 0;
}

void mb_host_clipboard_image(moonbit_bytes_t data) { (void)mb_host_clipboard_image_result(data); }


void mb_host_log(moonbit_string_t s) {
  int n = Moonbit_array_length(s);
  int bytes = WideCharToMultiByte(CP_UTF8, 0, (const WCHAR *)s, n, NULL, 0, NULL, NULL);
  char *u = (char *)malloc((size_t)bytes + 1);
  WideCharToMultiByte(CP_UTF8, 0, (const WCHAR *)s, n, u, bytes, NULL, NULL);
  u[bytes] = 0;
  fprintf(stdout, "%s\n", u);
  fflush(stdout);
  free(u);
  logs_line_wide(LOGS_LOG, (const WCHAR *)s, n);
}

void mb_win_log_utf8(const char *text, size_t n) {
  if (text && n > 0) logs_line(LOGS_LOG, text, n);
}

// The app over another app done (@hostapi.over_done): it never is here.
void mb_host_over_done(int32_t open_app) { (void)open_app; }

// A page in a browser's tab over the app (@hostapi.open_tab): the default browser, as open_url.
int32_t mb_host_open_url(moonbit_string_t s);
int32_t mb_host_open_tab(moonbit_string_t s) { return mb_host_open_url(s); }
void mb_host_close_tab(void) {}

// What holds the app up while it listens for a browser (@hostapi.hold_words): nothing here, the app runs on.
void mb_host_hold_words(moonbit_string_t channel, moonbit_string_t title, moonbit_string_t body) {
  (void)channel;
  (void)title;
  (void)body;
}

// Whether `scheme` is a URL protocol a desktop app registered (HKEY_CLASSES_ROOT\<scheme> with a "URL Protocol" value).
static int mb_win_has_url_protocol(const WCHAR *scheme) {
  HKEY k = NULL;
  if (RegOpenKeyExW(HKEY_CLASSES_ROOT, scheme, 0, KEY_READ, &k) != ERROR_SUCCESS) return 0;
  int ok = RegQueryValueExW(k, L"URL Protocol", NULL, NULL, NULL, NULL) == ERROR_SUCCESS;
  RegCloseKey(k);
  return ok;
}

// Whether URL `w` is a deep link to a desktop app the program names in INVAR_URL_SCHEMES (its INVAR_ENV resource or the
// environment: schemes split by ',', ';' or spaces, e.g. "myapp,myapp-staging"), registered here: <scheme>:… where
// HKEY_CLASSES_ROOT has that scheme as a URL protocol. Only schemes the program names: many registered ones run what
// they are given (ms-msdt:, search-ms:), so none is opened for being registered alone.
static int mb_win_app_link(const WCHAR *w) {
  const WCHAR *colon = wcschr(w, L':');
  size_t n = colon ? (size_t)(colon - w) : 0;
  if (n < 2 || n >= 64) return 0;
  for (size_t i = 0; i < n; i++) {
    WCHAR c = w[i];
    int alpha = (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z');
    int more = (c >= L'0' && c <= L'9') || c == L'+' || c == L'-' || c == L'.';
    int ok = alpha || (i > 0 && more);
    if (!ok) return 0;
  }
  const wchar_t *said = mb_win_env(L"INVAR_URL_SCHEMES");
  if (!said || !*said) return 0;
  const wchar_t *p = said;
  while (*p) {
    while (*p == L',' || *p == L';' || *p == L' ' || *p == L'\t') p++;
    const wchar_t *e = p;
    while (*e && *e != L',' && *e != L';' && *e != L' ' && *e != L'\t') e++;
    if ((size_t)(e - p) == n && _wcsnicmp(p, w, n) == 0) {
      WCHAR scheme[64];
      memcpy(scheme, w, n * sizeof(WCHAR));
      scheme[n] = 0;
      return mb_win_has_url_protocol(scheme);
    }
    p = e;
  }
  return 0;
}

// A URL handed to the system (@hostapi.open_url): validates the scheme synchronously (only http, https, mailto, or a
// deep link to a desktop app the program names and the system has registered: mb_win_app_link; nothing ShellExecute
// would run as a program), then dispatches ShellExecuteExW asynchronously on the background STA launch worker so the UI
// thread never blocks. Returns 1 when accepted by the launch queue; asynchronous Shell launch failures (a registered
// protocol whose program was deleted) are logged only.
int32_t mb_host_open_url(moonbit_string_t s) {
  int n = Moonbit_array_length(s);
  WCHAR *w = (WCHAR *)malloc(((size_t)n + 1) * sizeof(WCHAR));
  memcpy(w, s, (size_t)n * sizeof(WCHAR));
  w[n] = 0;
  int allowed = _wcsnicmp(w, L"http://", 7) == 0 || _wcsnicmp(w, L"https://", 8) == 0 || _wcsnicmp(w, L"mailto:", 7) == 0;
  if (!allowed) allowed = mb_win_app_link(w);
  int ok = 0;
  if (allowed) {
    // (its scheme and host alone on the log: its path, query and fragment may carry a code or a token)
    int bytes = WideCharToMultiByte(CP_UTF8, 0, w, n, NULL, 0, NULL, NULL);
    char *u = (char *)malloc((size_t)(bytes > 0 ? bytes : 0) + 1);
    if (u) {
      if (bytes > 0) WideCharToMultiByte(CP_UTF8, 0, w, n, u, bytes, NULL, NULL);
      u[bytes > 0 ? bytes : 0] = 0;
      char said[320];
      mb_url_said(u, said, sizeof said);
      char line[352];
      int k = snprintf(line, sizeof line, "open-url: %s", said);
      fprintf(stdout, "%s\n", line);
      fflush(stdout);
      logs_line(LOGS_LOG, line, k > 0 ? (size_t)k : 0);
      free(u);
    }
    if (invar_getenv("INVAR_SCRIPT") || invar_getenv("INVAR_DRIVE") || invar_getenv("INVAR_DRIVE_B64")) {
      ok = 1;
    } else {
      ok = mb_win_launch_url(w);
    }
  }
  free(w);
  return ok;
}

void mb_host_set_dock_visible(int32_t visible) { (void)visible; }

int32_t mb_host_permission_status(int32_t kind, moonbit_string_t target) {
  (void)kind;
  (void)target;
  return 0;
}

int32_t mb_host_permission_open_settings(int32_t kind) {
  const WCHAR *u = NULL;
  if (kind == 0) u = L"ms-settings:privacy-microphone";
  else if (kind == 1) u = L"ms-settings:privacy-webcam";
  else return 0;
  if (invar_getenv("INVAR_SCRIPT") || invar_getenv("INVAR_DRIVE") || invar_getenv("INVAR_DRIVE_B64")) return 1;
  return mb_win_launch_url(u);
}

int32_t mb_host_permission_request(int32_t kind, moonbit_string_t target) {
  (void)target;
  return mb_host_permission_open_settings(kind);
}

// The word around an offset (@hostapi.word_at): none from the host here yet (the app's own rule, words.pion).
double mb_host_word_at(moonbit_string_t text, int32_t off) {
  (void)text; (void)off;
  return -1;
}

// Whether the run is on its own clock (host_native.pion's own_clock): no run here is yet.
int32_t mb_host_own_clock(void) { return 0; }

int32_t mb_host_reduce_motion(void) {
  // the system's "show animations in Windows" off
  BOOL on = TRUE;
  SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &on, 0);
  return on ? 0 : 1;
}

// What the host did for the app is done (host_native.pion's set_outside): kind 1 an image decoded (win_image.cpp), 2 a
// native view ready, failed, or waiting on the app (win_views.cpp); told as each frame begins: on this thread, between
// frames (a PDF's page drawn among the images).
int32_t mb_host_set_outside(mb_outside_fn f) {
  outside_cb = f;
  if (f && mb_render_imports_untold()) embed_sync_timer(0);
  return 1;
}
// How many of the app's asks are not answered yet, and what they are, as the frame just built left it
// (host_native.pion's frame_awaiting): nothing here waits on it yet.
void mb_host_frame_awaiting(int32_t awaiting, moonbit_string_t what) {
  (void)awaiting;
  (void)what;
}

int32_t mb_host_bench_mode(void) {
  const char *b = invar_getenv("INVAR_BENCH");
  return b ? atoi(b) : 0;
}

void mb_host_exit(int32_t code) {
  win_quit_clean(code);
}

void mb_host_set_back(mb_back_fn f) { back_cb = f; }
// per-window back navigation toggle
void mb_host_back_enabled(int32_t on) { if (ws) ws->back_on = on ? 1 : 0; }
void mb_host_back_enabled_for(int32_t wid, int32_t on) {
  if (wid >= 0 && wid < MB_WINS && (wid == 0 || (win_slot_live(&win_slots[wid]) && !win_slots[wid].closing))) {
    win_slots[wid].back_on = on ? 1 : 0;
  }
}

// The app in front or not (@hostapi.set_app_state), whether the system is set to dark (@hostapi.system_dark), the
// title bar as the app is drawn (@hostapi.set_dark), the app's menus (@hostapi.menu_setup) and its environment
// (@hostapi.env): win_life.h.
// (words as the app sizes them, @hostapi.font_scale: the system's Text size, win_a11y.cpp)
// What the app was started to be used with (@hostapi.native_pointing): touch where the machine has a touch screen ready
// and no mouse, or is a tablet used as one (a convertible folded flat, a detachable off its keyboard); else keyboard
// and mouse. Slate mode (SM_CONVERTIBLESLATEMODE 0) counts only on a machine that can be a tablet, as Chromium reads it
// (IsDeviceUsedAsATablet): not docked, able to turn (a sensor, not a laptop's), a mobile's or a slate's by its power
// role; elsewhere its 0 means nothing (2026-10-26: a desktop PC with a touch digitizer, 0 there, started as touch: Enter
// a new line in the composer, touch's sizes).
#ifndef SM_DIGITIZER
#define SM_DIGITIZER 94
#endif
#ifndef SM_CONVERTIBLESLATEMODE
#define SM_CONVERTIBLESLATEMODE 0x2003
#endif
#ifndef SM_SYSTEMDOCKED
#define SM_SYSTEMDOCKED 0x2004
#endif
#ifndef NID_INTEGRATED_TOUCH
#define NID_INTEGRATED_TOUCH 0x01
#endif
#ifndef NID_EXTERNAL_TOUCH
#define NID_EXTERNAL_TOUCH 0x02
#endif
#ifndef NID_READY
#define NID_READY 0x80
#endif
// (the system's facts, judged in pointer_kinds.h: SM_MAXIMUMTOUCHES first, as Chromium asks it, so a machine that cannot
// be touched is never taken for a tablet)
static int used_as_tablet(void) {
  AR_STATE turn;
  int rotation = GetAutoRotationState(&turn) ? (int)turn : -1;
  POWER_PLATFORM_ROLE role = PowerDeterminePlatformRoleEx(POWER_PLATFORM_ROLE_V2);
  return mb_win_used_as_tablet(GetSystemMetrics(SM_MAXIMUMTOUCHES), GetSystemMetrics(SM_SYSTEMDOCKED), rotation, (int)role,
                               GetSystemMetrics(SM_CONVERTIBLESLATEMODE));
}
int32_t mb_host_native_pointing(void) {
  if (!mb_win_touch_ready(GetSystemMetrics(SM_DIGITIZER))) return 2;
  return (!GetSystemMetrics(SM_MOUSEPRESENT) || used_as_tablet()) ? 1 : 2;
}

// What pointing devices the machine has (@hostapi.pointer_kinds, @hostapi.hover_kinds), as Chromium tells the CSS
// `any-pointer` and `any-hover` (pointer_kinds.h): read as first asked, and again as a pointing device or a touch
// digitizer comes or goes (WM_POINTERDEVICECHANGE, WM_DEVICECHANGE), as a convertible folds (WM_SETTINGCHANGE's
// ConvertibleSlateMode) and as the app comes to the front (WM_ACTIVATEAPP), a frame asked where it changed. A remote
// desktop's virtual digitizer reports touch and is counted as one, as Chromium counts it.
#ifndef WM_POINTERDEVICECHANGE
#define WM_POINTERDEVICECHANGE 0x0238
#endif
static int pointer_kinds_now = 0, hover_kinds_now = 0, pointer_devices_told = 0;
static void win_pointer_kinds_reread(void) {
  int digitizer = GetSystemMetrics(SM_DIGITIZER), mouse = GetSystemMetrics(SM_MOUSEPRESENT) != 0;
  int tablet = used_as_tablet(), pointer = 0, hover = 0;
  mb_win_pointer_kinds(digitizer, mouse, tablet, &pointer, &hover);
  int first = pointer_kinds_now == 0;
  if (!pointer_devices_told && hwnd) {
    // (Windows 8 and on tell a window of a pointing device that comes or goes only where it asks)
    pointer_devices_told = RegisterPointerDeviceNotifications(hwnd, FALSE) ? 1 : -1;
  }
  if (pointer == pointer_kinds_now && hover == hover_kinds_now) return;
  // (the system's facts and what they made, once and on each change: no one's content in it)
  fprintf(stderr, "win: pointer kinds digitizer=0x%x max_touches=%d mouse=%d tablet=%d -> pointer=%d hover=%d\n", digitizer,
          GetSystemMetrics(SM_MAXIMUMTOUCHES), mouse, tablet, pointer, hover);
  pointer_kinds_now = pointer;
  hover_kinds_now = hover;
  if (!first) mb_host_request_frame();
}
// (asked before the first window was made, read again once it is, so it asks to be told of devices coming and going)
static void win_pointer_kinds_fresh(void) {
  if (mb_win_pointer_kinds_stale(pointer_kinds_now != 0, pointer_devices_told != 0, hwnd != NULL)) win_pointer_kinds_reread();
}
int32_t mb_host_pointer_kinds(void) {
  win_pointer_kinds_fresh();
  return pointer_kinds_now;
}
int32_t mb_host_hover_kinds(void) {
  win_pointer_kinds_fresh();
  return hover_kinds_now;
}
// Whether a keyboard is at hand (@hostapi.keyboard): a Windows PC's, always.
int32_t mb_host_keyboard(void) { return 1; }
// (the app's widgets for the system's accessibility, @hostapi.a11y_on and a11y_tree: win_a11y.cpp's UI Automation)

// Sharing (@hostapi.share, @hostapi.shared_in): no share sheet here yet; nothing comes in.
int32_t mb_host_share(moonbit_string_t text, moonbit_string_t name, moonbit_string_t mime, moonbit_bytes_t data) {
  (void)text; (void)name; (void)mime; (void)data;
  return 0;
}
moonbit_string_t mb_host_shared_in(void) { return moonbit_make_string_raw(0); }
moonbit_bytes_t mb_host_shared_in_file(int32_t i) { (void)i; return moonbit_make_bytes(0, 0); }

// Updates (@hostapi.app_version, update_fetch, update_apply, update_state): win_update.h.

// What the app is and where it keeps its data (@hostapi.data_root, preferred_languages, app_version_string; the web
// view's runtime: win_views.cpp). Strings handed on malloc'd, UTF-8 (host_native.pion frees them): NULL is "".
static char *win_utf8_dup(const WCHAR *w) {
  int n = w && *w ? WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL) : 0;
  char *out = (char *)malloc(n > 0 ? (size_t)n : 1);
  if (!out) return NULL;
  out[0] = 0;
  if (n > 0 && !WideCharToMultiByte(CP_UTF8, 0, w, -1, out, n, NULL, NULL)) out[0] = 0;
  return out;
}

// The host's own data folder (win_life.h data_root: INVAR_DATA_DIR's, else <local app data>\<id>, or
// invar-<this program's tag> for a program that is no app): its path alone, never made here (whoever writes in it makes
// it, on a thread of its own).
char *mb_host_data_root(void) { return win_utf8_dup(mb_win_data_root()); }

static wchar_t *collation_wide(const char *bytes, int64_t len, int *count) {
  if (len > INT_MAX) return NULL;
  wchar_t *wide = (wchar_t *)malloc(((size_t)len + 1) * sizeof(wchar_t));
  if (!wide) return NULL;
  *count = len ? MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes, (int)len, wide, (int)len) : 0;
  if (len && !*count) {
    free(wide);
    return NULL;
  }
  wide[*count] = 0;
  return wide;
}

int32_t mb_host_locale_compare(const char *a, int64_t al, const char *b, int64_t bl,
                               const char *locale, int64_t len) {
  int na, nb, nl, order = 0;
  wchar_t *wa = collation_wide(a, al, &na), *wb = collation_wide(b, bl, &nb);
  wchar_t *tag = len && len < LOCALE_NAME_MAX_LENGTH && !memchr(locale, 0, (size_t)len)
                     ? collation_wide(locale, len, &nl) : NULL;
  if (wa && wb) {
    if (tag) order = CompareStringEx(tag, 0, wa, na, wb, nb, NULL, NULL, 0);
    if (!order) order = CompareStringEx(LOCALE_NAME_USER_DEFAULT, 0, wa, na, wb, nb, NULL, NULL, 0);
  }
  free(tag);
  free(wb);
  free(wa);
  return order ? order - CSTR_EQUAL : mb_locale_bytes(a, (size_t)al, b, (size_t)bl);
}

// The person's UI languages, most preferred first (GetUserPreferredUILanguages: their settings' list, the system's
// after it), else their locale's name; as BCP-47 tags one a line (locale_parse.h).
char *mb_host_preferred_languages(void) {
  char list[MB_LOCALE_LIST_MOST] = "";
  ULONG count = 0, len = 0;
  if (GetUserPreferredUILanguages(MUI_LANGUAGE_NAME, &count, NULL, &len) && len > 1 && len < 8192) {
    WCHAR *names = (WCHAR *)malloc((size_t)len * sizeof(WCHAR));
    if (names && GetUserPreferredUILanguages(MUI_LANGUAGE_NAME, &count, names, &len) && len > 0) {
      names[len - 1] = 0;  // (its double 0 as said; never read past it whatever it says)
      for (const WCHAR *p = names; p < names + len && *p;) {
        size_t pn = wcsnlen(p, (size_t)(names + len - p));
        char tag[MB_LOCALE_TAG_MOST + 1];
        int n = pn < MB_LOCALE_TAG_MOST
                    ? WideCharToMultiByte(CP_UTF8, 0, p, (int)pn, tag, (int)sizeof tag - 1, NULL, NULL)
                    : 0;
        if (n > 0) mb_locale_list_add(list, sizeof list, tag, (size_t)n);
        p += pn + 1;
      }
    }
    free(names);
  }
  if (!list[0]) {
    WCHAR name[LOCALE_NAME_MAX_LENGTH];
    char tag[MB_LOCALE_TAG_MOST + 1];
    int n = GetUserDefaultLocaleName(name, LOCALE_NAME_MAX_LENGTH) > 0
                ? WideCharToMultiByte(CP_UTF8, 0, name, -1, tag, (int)sizeof tag, NULL, NULL)
                : 0;
    if (n > 1) mb_locale_list_add(list, sizeof list, tag, (size_t)n - 1);
  }
  size_t ln = strlen(list);
  char *out = (char *)malloc(ln + 1);
  if (out) memcpy(out, list, ln + 1);
  return out;
}

// The version people read: INVAR_APP_VERSION where the program says one (its environment or its own INVAR_ENV, as
// app_env reads any), else its own file's ProductVersion (its version resource's first language, as Explorer shows
// it); "" where neither says one. (Not VS_FIXEDFILEINFO's numbers: an app's are 0.1.<build>.0, win_update.h.)
// `n` characters at `w` (no 0 at their end needed), malloc'd UTF-8.
static char *win_utf8_dup_n(const WCHAR *w, size_t n) {
  int un = w && n > 0 && n < INT_MAX ? WideCharToMultiByte(CP_UTF8, 0, w, (int)n, NULL, 0, NULL, NULL) : 0;
  char *out = (char *)malloc(un > 0 ? (size_t)un + 1 : 1);
  if (!out) return NULL;
  if (un > 0 && WideCharToMultiByte(CP_UTF8, 0, w, (int)n, out, un, NULL, NULL) == un) out[un] = 0;
  else out[0] = 0;
  return out;
}
char *mb_host_app_version_string(void) {
  const WCHAR *said = app_env(L"INVAR_APP_VERSION");
  if (said && *said) return win_utf8_dup(said);
  WCHAR self[MAX_PATH * 2];
  DWORD sn = GetModuleFileNameW(NULL, self, MAX_PATH * 2);
  if (!sn || sn >= MAX_PATH * 2) return win_utf8_dup(L"");
  DWORD ignored = 0, n = GetFileVersionInfoSizeW(self, &ignored);
  void *info = n ? malloc(n) : NULL;
  char *out = NULL;
  if (info && GetFileVersionInfoW(self, 0, n, info)) {
    // (its first language's table, as Explorer reads it; a resource with no Translation: US English, Unicode)
    struct {
      WORD lang, cp;
    } *tr = NULL;
    UINT tn = 0;
    WORD lang = 0x0409, cp = 0x04b0;
    if (VerQueryValueW(info, L"\\VarFileInfo\\Translation", (void **)&tr, &tn) && tr && tn >= sizeof *tr)
      lang = tr->lang, cp = tr->cp;
    WCHAR key[64];
    _snwprintf(key, 64, L"\\StringFileInfo\\%04x%04x\\ProductVersion", lang, cp);
    key[63] = 0;
    WCHAR *v = NULL;
    UINT vn = 0;
    if (VerQueryValueW(info, key, (void **)&v, &vn) && v && vn > 0) out = win_utf8_dup_n(v, wcsnlen(v, vn));
  }
  free(info);
  return out ? out : win_utf8_dup(L"");
}
// A package for the system's installer (@hostapi.install_package): none here, said on the system channel (system.pion):
// its name as UTF-8, escaped for JSON.
void mb_host_install_package(moonbit_string_t name, moonbit_bytes_t data) {
  (void)data;
  int n = Moonbit_array_length(name);
  int u = WideCharToMultiByte(CP_UTF8, 0, (LPCWCH)name, n, NULL, 0, NULL, NULL);
  char *utf8 = (char *)malloc((size_t)u + 1);
  WideCharToMultiByte(CP_UTF8, 0, (LPCWCH)name, n, utf8, u, NULL, NULL);
  char *out = (char *)malloc((size_t)u * 6 + 64);
  size_t o = (size_t)sprintf(out, "{\"install\":{\"name\":\"");
  for (int i = 0; i < u; i++) {
    unsigned char ch = (unsigned char)utf8[i];
    if (ch == '"' || ch == '\\') out[o++] = '\\', out[o++] = (char)ch;
    else if (ch < 0x20) o += (size_t)sprintf(out + o, "\\u%04x", ch);
    else out[o++] = (char)ch;
  }
  o += (size_t)sprintf(out + o, "\",\"error\":\"unsupported\"}}");
  mb_post("system", out, o, NULL, 0);
  free(out);
  free(utf8);
}
int32_t mb_host_install_package_begin(moonbit_string_t name) {
  mb_host_install_package(name, NULL);
  return 0;
}
int32_t mb_host_install_package_append(int32_t handle, moonbit_bytes_t data) {
  (void)handle; (void)data; return 0;
}
void mb_host_install_package_finish(int32_t handle) { (void)handle; }
void mb_host_install_package_end(int32_t handle) { (void)handle; }

int32_t mb_host_share_begin(moonbit_string_t name, moonbit_string_t mime) {
  (void)name; (void)mime; return 0;
}
int32_t mb_host_share_append(int32_t handle, moonbit_bytes_t data) {
  (void)handle; (void)data; return 0;
}
int32_t mb_host_share_finish(int32_t handle) { (void)handle; return 0; }
void mb_host_share_end(int32_t handle) { (void)handle; }


// Turned sideways for a film (@hostapi.set_sideways): a window does not turn.
void mb_host_set_sideways(int32_t on) { (void)on; }
// Let turn as held (@hostapi.set_turnable): a window does not turn, and is not held upright.
int32_t mb_host_set_turnable(int32_t on) { (void)on; return 0; }
// Explicit system-bar hiding (@hostapi.set_system_bars_hidden): iOS-only.
void mb_host_set_system_bars_hidden(int32_t hidden) { (void)hidden; }

// The performance record (@hostapi.perf_state), kept as iOS's is (win_logs.h), in the app's log folder with its other
// log files. No program with no id of its own (a demo) keeps one.
int32_t mb_host_perf_state(void) { return logs_perf_state(); }
void mb_host_set_perf(int32_t on) { logs_set_perf(on); }
void mb_host_perf_line(moonbit_string_t line) {
  if (logs_perf_on) logs_line_wide(LOGS_PERF, (const WCHAR *)line, Moonbit_array_length(line));
}
moonbit_string_t mb_host_perf_where(void) {
  int running = logs_perf_state() >= 0, n = running ? (int)wcslen(logs_dir) : 0;
  moonbit_string_t out = moonbit_make_string_raw(n);
  if (n) memcpy(out, logs_dir, (size_t)n * sizeof(WCHAR));
  return out;
}
double mb_host_perf_size(void) { return logs_perf_bytes; }
// (nothing shares it here, no share sheet: its folder is opened instead, mb_host_perf_open)
moonbit_bytes_t mb_host_perf_read(void) { return moonbit_make_bytes(0, 0); }
// Whether the record's folder can be opened here (go 0), or opened (go 1) (@hostapi.perf_open).
int32_t mb_host_perf_open(int32_t go) { return go ? logs_open() : logs_perf_state() >= 0; }

// Notifications (notify.pion): the system's toasts, win_notify.cpp.

// Scripted runs' input given to the host (packages/ui/src/drive.pion): the window's picture saved (4), a notification tapped (6)
// or looked for (7) by its words (win_notify.cpp), the window resized to "<w>x<h>" points (8), the runner's directory
// watched (9); the rest is sent to the app itself.
int32_t mb_host_drive(int32_t kind, moonbit_string_t text) {
  // the directory the run's runner says what it has done in, watched (done_watch.h)
  if (kind == 9) return mb_done_watch(text);
  int n = Moonbit_array_length(text);
  wchar_t w[1024];
  if (n > 1023) n = 1023;
  memcpy(w, text, (size_t)n * sizeof(wchar_t));
  w[n] = 0;
  if (kind == 6 || kind == 7) return mb_notice_drive(kind == 6, w);
  if (kind == 4) {
    int ok = mb_render_snapshot(w);
    char u[2048];
    WideCharToMultiByte(CP_UTF8, 0, w, -1, u, sizeof u, NULL, NULL);
    fprintf(stdout, "SHOT %s %s\n", u, ok ? "ok" : "failed");
    fflush(stdout);
    return 1;
  }
  if (kind == 8) {
    double cw = 0, ch = 0;
    if (swscanf(w, L"%lfx%lf", &cw, &ch) != 2 || cw <= 0 || ch <= 0) return 0;
    if (first_refused("a resize the runner asked")) return 0;
    UINT dpi = GetDpiForWindow(hwnd);
    RECT r = {0, 0, (LONG)lround(cw * ws->scale), (LONG)lround(ch * ws->scale)};
    win_refresh_top_inset(&win_slots[0]);
    window_for_client_top(&r, dpi, win_slots[0].inset, win_slots[0].top_inset_px);
    SetWindowPos(hwnd, NULL, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER);
    fprintf(stdout, "RESIZED %.0fx%.0f\n", cw, ch);
    fflush(stdout);
    ws->want_frame = 1;
    return 1;
  }
  return 0;
}

// The window as the app wants it, asked before `run` (@hostapi.window_setup): with `inset`, no title bar of the
// system's (WM_NCCALCSIZE), the app's top row is it, its buttons the app's.

void mb_host_window_setup(double min_w, double min_h, double w, double h, int32_t inset) {
  setup_inset = inset != 0;
  setup_min_w = min_w;
  setup_min_h = min_h;
  win_slots[0].inset = setup_inset;
  win_slots[0].min_w = min_w;
  win_slots[0].min_h = min_h;
  setup_w = w;
  setup_h = h;
}

static int win_supports_backdrop(void) {
  const wchar_t *no = mb_win_env(L"INVAR_NO_DCOMP");
  int dcomp_disabled = (no && *no && *no != L'0') ? 1 : 0;
  if (dcomp_disabled) return 0;
  typedef LONG(WINAPI * RtlGetVersionFn)(OSVERSIONINFOW *);
  HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
  if (!ntdll) return 0;
  RtlGetVersionFn fn = (RtlGetVersionFn)GetProcAddress(ntdll, "RtlGetVersion");
  if (!fn) return 0;
  OSVERSIONINFOW vi = {sizeof vi};
  if (fn(&vi) != 0) return 0;
  // Windows 11 22H2 (build 22621) introduced DWMWA_SYSTEMBACKDROP_TYPE (attribute 38).
  return mb_win_backdrop_build_supported((uint32_t)vi.dwMajorVersion, (uint32_t)vi.dwBuildNumber, dcomp_disabled);
}

static int win_backdrop_mode_for_slot(int wid) {
  WinSlot *w = &win_slots[wid];
  int supported = w->corner_radius > 0.0 ? w->host_brush_enabled : win_supports_backdrop();
  return mb_win_backdrop_mode(w->clear, w->panel || w->borderless, w->corner_radius,
                              mb_render_composed(wid), supported);
}

static int win_apply_backdrop(int wid, int kind) {
  if (kind < 0 || kind > 5) return 0;
  if (wid < 0 || wid >= MB_WINS) return 0;
  WinSlot *w = &win_slots[wid];
  if (!w->h || w->closing) return kind == 0;
  if (!kind) {
    if (!w->backdrop) return 1;
    if (w->backdrop_host) {
      if (!w->backdrop_rect_on) {
        mb_win_panel_backdrop_release(w->h);
        w->backdrop_host = 0;
      }
    } else {
      DWORD bt = MB_DWMSBT_NONE;
      DwmSetWindowAttribute(w->h, MB_DWMWA_SYSTEMBACKDROP_TYPE, &bt, sizeof bt);
      if (!w->no_redir) {
        MARGINS zero = {0, 0, 0, 0};
        DwmExtendFrameIntoClientArea(w->h, &zero);
      }
    }
  } else {
    int mode = win_backdrop_mode_for_slot(wid);
    if (!mode) return 0;
    if (mode == 2) {
      if (w->backdrop_rect_on) {
        if (!win_apply_backdrop_rect(wid)) {
          if (w->backdrop_host) win_apply_backdrop(wid, 0);
          return 0;
        }
      } else {
        RECT c;
        if (!GetClientRect(w->h, &c) ||
            !mb_win_panel_backdrop_set(w->h, c.right, c.bottom, (float)(w->corner_hit_r * w->scale), 1)) {
          if (w->backdrop_host) win_apply_backdrop(wid, 0);
          return 0;
        }
        w->backdrop_host = 1;
      }
    } else {
      DWORD bt = (DWORD)mb_win_backdrop_dwm_type(kind);
      int m = mb_win_backdrop_frame_margin(w->no_redir, 1);
      MARGINS margins = {m, m, m, m};
      if (FAILED(DwmExtendFrameIntoClientArea(w->h, &margins)) && m != 0) return 0;
      if (FAILED(DwmSetWindowAttribute(w->h, MB_DWMWA_SYSTEMBACKDROP_TYPE, &bt, sizeof bt))) {
        if (m != 0) {
          MARGINS zero = {0, 0, 0, 0};
          DwmExtendFrameIntoClientArea(w->h, &zero);
        }
        return 0;
      }
    }
  }
  w->backdrop = kind;
  mb_render_set_clear(wid, kind ? 1 : w->clear);
  InvalidateRect(w->h, NULL, TRUE);
  w->want_frame = 1;
  return 1;
}

static void embed_ensure_sys_listener(void);
static int win_ensure_host_brush(WinSlot *w);

static int win_backdrop_available(int wid) {
  WinSlot *w = &win_slots[wid];
  int mode = win_backdrop_mode_for_slot(wid);
  if (mode == 2) return mb_win_panel_backdrop_supported();
  if (mode != 0) return 1;
  if (w->is_embedded_texture || !w->clear || !mb_render_composed(wid)) return 0;
  if (!w->is_embedded_child && !w->host_brush_enabled) return 0;
  if (w->is_embedded_child) {
    embed_ensure_sys_listener();
    if (!embed_sys_hwnd) mb_win_panel_backdrop_invalidate_support();
  }
  if (!mb_win_panel_backdrop_supported()) return 0;
  HWND prev_root = w->backdrop_root_hwnd;
  int prev_brush = w->host_brush_enabled;
  int brush_ok = win_ensure_host_brush(w);
  int has_root = w->is_embedded_child ? (w->backdrop_root_hwnd != NULL) : 1;
  if (!mb_win_backdrop_rect_allowed(w->is_embedded_child, w->is_embedded_texture, w->clear, 1, 1,
                                    brush_ok, has_root)) {
    return 0;
  }
  if (w->is_embedded_child && w->backdrop_rect_on && !w->backdrop_host &&
      (w->backdrop_root_hwnd != prev_root || w->host_brush_enabled != prev_brush)) {
    win_panel_changed(wid);
  }
  return 1;
}

int32_t mb_host_window_backdrop_supported(void) {
  if (render_ready && win_active >= 0 && win_active < MB_WINS && win_slots[win_active].is_embedded_texture)
    return 0;
  if (!render_ready || win_active < 0 || win_active >= MB_WINS || !win_slots[win_active].h)
    return win_supports_backdrop();
  return win_backdrop_available(win_active);
}

int32_t mb_host_system_glass_supported(void) { return 0; }

int32_t mb_host_set_window_backdrop(int32_t kind) {
  if (kind < 0 || kind > 5) return 0;
  if (win_slot_is_overlay(win_active)) return 0;
  if (!render_ready || !win_slots[0].h) {
    if (kind == 0) {
      setup_backdrop = 0;
      return 1;
    }
    if (!win_supports_backdrop()) return 0;
    setup_backdrop = kind;
    return 1;
  }
  if (!win_apply_backdrop(win_active, kind)) return 0;
  win_backdrop_wanted(win_active, kind);
  return 1;
}

static void embed_ensure_sys_listener(void) {
  if (!embed_mode || embed_sys_hwnd || !*win_class) return;
  embed_sys_hwnd = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, win_class, L"", WS_POPUP, 0, 0, 0, 0, NULL,
                                   NULL, GetModuleHandleW(NULL), NULL);
  if (!embed_sys_hwnd) return;
  if (!embed_sys_power_notify) {
    embed_sys_power_notify = RegisterPowerSettingNotification(embed_sys_hwnd, &mb_guid_session_display_status,
                                                              DEVICE_NOTIFY_WINDOW_HANDLE);
    if (!embed_sys_power_notify) {
      embed_sys_power_notify = RegisterPowerSettingNotification(embed_sys_hwnd, &mb_guid_console_display_state,
                                                                DEVICE_NOTIFY_WINDOW_HANDLE);
    }
  }
  if (!wts_mod) wts_mod = LoadLibraryExW(L"wtsapi32.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (wts_mod) {
    mb_wts_reg_fn reg = (mb_wts_reg_fn)GetProcAddress(wts_mod, "WTSRegisterSessionNotification");
    if (reg && reg(embed_sys_hwnd, NOTIFY_FOR_THIS_SESSION)) {
      embed_sys_wts_registered = 1;
      if (win_wts_query_locked() == 1) win_suspend.session_locked = 1;
    }
  }
}

static int win_ensure_host_brush(WinSlot *w) {
  if (!w->h) return 0;
  if (!w->is_embedded_child) return w->host_brush_enabled;
  HWND prev_root = w->backdrop_root_hwnd;
  int prev_brush = w->host_brush_enabled;
  HWND root = GetAncestor(w->h, GA_ROOT);
  if (!root || root == w->h || !IsWindow(root)) {
    w->host_brush_enabled = 0;
    w->backdrop_root_hwnd = NULL;
    if (w->backdrop_rect_on && (prev_root != NULL || prev_brush != 0)) w->backdrop_rect_dirty = 1;
    return 0;
  }
  if (root != w->backdrop_root_hwnd || !w->host_brush_enabled) {
    BOOL enable = TRUE;
    w->host_brush_enabled =
        SUCCEEDED(DwmSetWindowAttribute(root, MB_DWMWA_USE_HOSTBACKDROPBRUSH, &enable, sizeof enable)) ? 1 : 0;
    w->backdrop_root_hwnd = w->host_brush_enabled ? root : NULL;
    if (w->backdrop_rect_on &&
        (w->backdrop_root_hwnd != prev_root || w->host_brush_enabled != prev_brush)) {
      w->backdrop_rect_dirty = 1;
    }
  }
  return w->host_brush_enabled;
}

static int win_apply_backdrop_rect(int wid) {
  if (wid < 0 || wid >= MB_WINS) return 0;
  WinSlot *w = &win_slots[wid];
  if (!w->h || w->closing || !w->backdrop_rect_on) return 0;
  if (w->is_embedded_texture || !w->clear) {
    w->backdrop_rect_dirty = 0;
    return 0;
  }
  int composed = mb_render_composed(wid);
  int panel_ok = mb_win_panel_backdrop_supported();
  if (!composed || !panel_ok) {
    w->backdrop_rect_dirty = 0;
    if (w->backdrop_host && !w->backdrop) {
      mb_win_panel_backdrop_release(w->h);
      w->backdrop_host = 0;
    } else if (w->backdrop) {
      win_panel_changed(wid);
    }
    return 0;
  }
  int brush_ok = win_ensure_host_brush(w);
  int has_root = w->is_embedded_child ? (w->backdrop_root_hwnd != NULL) : 1;
  int allowed = mb_win_backdrop_rect_allowed(w->is_embedded_child, w->is_embedded_texture, w->clear, composed, panel_ok,
                                             brush_ok, has_root);
  HWND root = w->is_embedded_child ? w->backdrop_root_hwnd : w->h;
  int visible = IsWindowVisible(w->h) != 0;
  int iconic = root ? (IsIconic(root) != 0) : 0;
  RECT c = {0, 0, 0, 0};
  if (visible && !iconic) (void)GetClientRect(w->h, &c);
  int act = mb_win_backdrop_rect_action(w->backdrop_rect_on, allowed, visible, iconic, win_render_suspended(), c.right,
                                        c.bottom);
  if (act < 0) {
    w->backdrop_rect_dirty = 0;
    if (w->backdrop_host && !w->backdrop) {
      mb_win_panel_backdrop_release(w->h);
      w->backdrop_host = 0;
    }
    return 0;
  }
  if (act == 0) {
    w->backdrop_rect_visible = 0;
    w->backdrop_rect_dirty = 1;
    if (mb_win_backdrop_rect_should_release_on_hide(w->backdrop_rect_on, w->backdrop_host, w->backdrop, w->keep_warm,
                                                    iconic, win_render_suspended())) {
      mb_win_panel_backdrop_release(w->h);
      w->backdrop_host = 0;
    }
    return 1;
  }
  double sc = w->scale > 0.0 ? w->scale : 1.0;
  if (!mb_win_backdrop_rect_scaled_valid(w->backdrop_rect[0], w->backdrop_rect[1], w->backdrop_rect[2],
                                         w->backdrop_rect[3], w->backdrop_rect[4], sc)) {
    w->backdrop_rect_dirty = 0;
    return 0;
  }
  if (!mb_win_panel_backdrop_set_rect(w->h, c.right, c.bottom, (float)(w->backdrop_rect[0] * sc),
                                      (float)(w->backdrop_rect[1] * sc), (float)(w->backdrop_rect[2] * sc),
                                      (float)(w->backdrop_rect[3] * sc), (float)(w->backdrop_rect[4] * sc), 1)) {
    w->backdrop_rect_dirty = 0;
    w->backdrop_host = mb_win_panel_backdrop_status(w->h) >= 0 ? 1 : 0;
    if (w->backdrop_host && !w->backdrop) {
      mb_win_panel_backdrop_release(w->h);
      w->backdrop_host = 0;
    }
    return 0;
  }
  w->backdrop_host = 1;
  w->backdrop_rect_dirty = 0;
  w->backdrop_rect_visible = 1;
  return 1;
}

static void win_reconcile_backdrop_rect_slot(int wid, WinSlot *w) {
  if (!w->h || w->closing || !w->backdrop_rect_on) return;
  HWND cur_root = w->is_embedded_child ? GetAncestor(w->h, GA_ROOT) : w->h;
  int visible = IsWindowVisible(w->h) != 0;
  int iconic = cur_root ? (IsIconic(cur_root) != 0) : 0;
  RECT c = {0, 0, 0, 0};
  if (visible && !iconic) (void)GetClientRect(w->h, &c);
  int now_vis = visible && !iconic && !win_render_suspended() && c.right > 0 && c.bottom > 0;
  int became_visible = now_vis && !w->backdrop_rect_visible;
  w->backdrop_rect_visible = now_vis;
  if (!now_vis) {
    if (mb_win_backdrop_rect_should_release_on_hide(w->backdrop_rect_on, w->backdrop_host, w->backdrop, w->keep_warm,
                                                    iconic, win_render_suspended())) {
      mb_win_panel_backdrop_release(w->h);
      w->backdrop_host = 0;
      w->want_frame = 1;
    } else if (w->backdrop_host) {
      w->backdrop_rect_dirty = 1;
    }
    return;
  }
  int root_changed = w->is_embedded_child && cur_root != w->backdrop_root_hwnd;
  if (became_visible || root_changed || w->backdrop_rect_dirty) {
    if (became_visible && embed_mode) mb_win_panel_backdrop_invalidate_support();
    int was_host = w->backdrop_host;
    (void)win_apply_backdrop_rect(wid);
    if (w->backdrop_host != was_host) {
      w->want_frame = 1;
      if (embed_mode) embed_schedule_wake();
    }
  }
}

static void win_reconcile_backdrop_rects(void) {
  for (int k = 1; k < MB_WINS; ++k) {
    if (win_slot_live(&win_slots[k]) && win_slots[k].backdrop_rect_on) {
      win_reconcile_backdrop_rect_slot(k, &win_slots[k]);
    }
  }
}

static void win_sync_backdrop_rect(int wid, WinSlot *w) {
  if (!w->h || w->closing || !w->backdrop_rect_on) return;
  win_reconcile_backdrop_rect_slot(wid, w);
  if (w->backdrop_host && w->backdrop_rect_visible) {
    RECT c;
    double sc = w->scale > 0.0 ? w->scale : 1.0;
    if (GetClientRect(w->h, &c) && c.right > 0 && c.bottom > 0 &&
        mb_win_backdrop_rect_scaled_valid(w->backdrop_rect[0], w->backdrop_rect[1], w->backdrop_rect[2],
                                          w->backdrop_rect[3], w->backdrop_rect[4], sc)) {
      mb_win_panel_backdrop_resize_rect(w->h, c.right, c.bottom, (float)(w->backdrop_rect[0] * sc),
                                        (float)(w->backdrop_rect[1] * sc), (float)(w->backdrop_rect[2] * sc),
                                        (float)(w->backdrop_rect[3] * sc), (float)(w->backdrop_rect[4] * sc));
      w->backdrop_rect_dirty = 0;
    }
  }
}

int32_t mb_host_set_window_backdrop_rect(double x, double y, double w, double h, double radius) {
  if (win_slot_is_overlay(win_active)) return 0;
  int kind = mb_win_backdrop_rect_kind(x, y, w, h);
  // Non-finite geometry is refused without touching an active rect; a non-empty one before the first window, said.
  if (kind < 0) return 0;
  if (kind > 0 && first_refused("setting a window backdrop rect")) return 0;
  if (!render_ready || win_active < 0 || win_active >= MB_WINS || !win_slots[win_active].h ||
      win_slots[win_active].closing) {
    return kind == 0 ? 1 : 0;
  }
  WinSlot *s = &win_slots[win_active];
  if (kind == 0) {
    s->backdrop_rect_on = 0;
    s->backdrop_rect_dirty = 0;
    s->backdrop_rect_visible = 0;
    if (s->backdrop_host && !s->backdrop) {
      mb_win_panel_backdrop_release(s->h);
      s->backdrop_host = 0;
    } else if (s->backdrop) {
      if (s->backdrop_host) win_sync_panel(win_active, s);
      else (void)win_apply_backdrop(win_active, s->backdrop);
    }
    return 1;
  }
  // Reject ineligible opaque/texture surfaces or float-overflowing coordinates up front
  // without disturbing an active window-wide backdrop or previous clipped rect.
  if (s->is_embedded_texture || !s->clear) return 0;
  double sc_check = s->scale > 0.0 ? s->scale : 1.0;
  if (!mb_win_backdrop_rect_scaled_valid(x, y, w, h, radius, sc_check)) return 0;
  if (embed_mode) embed_ensure_sys_listener();
  int prev_on = s->backdrop_rect_on;
  int prev_dirty = s->backdrop_rect_dirty;
  int prev_vis = s->backdrop_rect_visible;
  double prev_rect[5];
  memcpy(prev_rect, s->backdrop_rect, sizeof prev_rect);
  s->backdrop_rect[0] = x;
  s->backdrop_rect[1] = y;
  s->backdrop_rect[2] = w;
  s->backdrop_rect[3] = h;
  s->backdrop_rect[4] = mb_win_corner_radius_norm(radius);
  s->backdrop_rect_on = 1;
  s->backdrop_rect_dirty = 1;
  mb_render_set_panel_changed(win_active, win_panel_changed);
  if (embed_mode && !s->backdrop_host) mb_win_panel_backdrop_invalidate_support();
  if (!win_apply_backdrop_rect(win_active)) {
    s->backdrop_host = mb_win_panel_backdrop_status(s->h) >= 0 ? 1 : 0;
    s->backdrop_rect_on = prev_on;
    s->backdrop_rect_dirty = prev_on ? prev_dirty : 0;
    s->backdrop_rect_visible = prev_vis;
    memcpy(s->backdrop_rect, prev_rect, sizeof prev_rect);
    if (prev_on) {
      if (!s->backdrop_host && prev_vis) {
        if (!win_apply_backdrop_rect(win_active)) s->backdrop_rect_dirty = 0;
      }
    } else if (s->backdrop && !s->backdrop_host) {
      if (!win_apply_backdrop(win_active, s->backdrop)) (void)win_apply_backdrop(win_active, 0);
    }
    return 0;
  }
  return 1;
}
int32_t mb_host_set_window_backdrop_appearance(int32_t code) {
  (void)code;
  return 0;
}
int32_t mb_host_set_window_backdrop_opacity(double opacity) {
  (void)opacity;
  return 0;
}

// Whether the app's top row is the window's title bar (an inset window, maximized too, not filling its monitor), the
// window's buttons in it the app's: the window in place's.
int32_t mb_host_window_inset(void) {
  // (the first window not made yet: as it is to be, its inset as set up, none full screen)
  if (first_held()) return setup_inset && !mb_host_full_screen();
  return ws->inset && !ws->full_screen;
}
// The window in place filling its monitor (@hostapi.full_screen), and made to or back: no frame of the system's, its
// monitor's whole rectangle (the taskbar's too); back to its place, its styles and its frame as they were.
static int first_held(void) { return !hwnd && !embed_mode && win_active == 0; }
int32_t mb_host_full_screen(void) {
  if (first_held()) return first_full_screen_said && mb_first_said_has(&first_said, MB_SAID_FULL_SCREEN);
  return ws->h && ws->full_screen ? 1 : 0;
}
// (acts on `win_active`; app code never runs inside a framework overlay's tree, so no overlay guard is needed here)
void mb_host_set_full_screen(int32_t on) {
  if (first_held()) {
    first_full_screen_said = on != 0;
    mb_first_said_put(&first_said, MB_SAID_FULL_SCREEN);
    return;
  }
  HWND h = ws->h;
  if (!h || (on != 0) == ws->full_screen) return;
  if (on) {
    MONITORINFO mi;
    memset(&mi, 0, sizeof mi);
    mi.cbSize = sizeof mi;
    ws->saved_place.length = sizeof ws->saved_place;
    if ((!mb_win_place_capture(h, 0, NULL, &ws->saved_place) && !GetWindowPlacement(h, &ws->saved_place)) ||
        !GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi))
      return;
    ws->saved_style = GetWindowLongPtrW(h, GWL_STYLE);
    ws->saved_ex_style = GetWindowLongPtrW(h, GWL_EXSTYLE);
    ws->full_screen = 1;
    SetWindowLongPtrW(h, GWL_STYLE, ws->saved_style & ~(LONG_PTR)(WS_CAPTION | WS_THICKFRAME));
    SetWindowLongPtrW(h, GWL_EXSTYLE,
                      ws->saved_ex_style & ~(LONG_PTR)(WS_EX_DLGMODALFRAME | WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE |
                                                       WS_EX_STATICEDGE));
    SetWindowPos(h, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                 mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
  } else {
    ws->full_screen = 0;
    LONG_PTR live_ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
    uintptr_t preserve_ex = (uintptr_t)(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST);
    LONG_PTR restored_ex = (LONG_PTR)mb_win_fullscreen_restore_ex_style(
        (uintptr_t)ws->saved_ex_style, (uintptr_t)live_ex, preserve_ex);
    SetWindowLongPtrW(h, GWL_STYLE, ws->saved_style);
    SetWindowLongPtrW(h, GWL_EXSTYLE, restored_ex);
    SetWindowPlacement(h, &ws->saved_place);
    SetWindowPos(h, NULL, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    if (mb_win_fullscreen_exit_should_apply_level(
            ws->desired_level, ws->step_down_on_resign, ws->panel, (live_ex & (LONG_PTR)WS_EX_TOPMOST) != 0)) {
      win_apply_slot_level(ws);
    }
  }
  win_refresh_top_inset(ws);
  ws->want_frame = 1;
}
void mb_host_window_buttons_down(double by, double ms) { (void)by; (void)ms; }
void mb_host_window_buttons_down_for(int32_t wid, double by, double ms) { (void)wid; (void)by; (void)ms; }

// Framed windows follow the system. A composed panel uses the radius of its visual clip.
double mb_host_window_corner(void) {
  static int build = -1;
  if (build < 0) {
    build = 0;
    typedef LONG(WINAPI * rtl_get_version)(OSVERSIONINFOW *);
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    rtl_get_version get = nt ? (rtl_get_version)(void *)GetProcAddress(nt, "RtlGetVersion") : NULL;
    OSVERSIONINFOW v = {sizeof v};
    if (get && get(&v) == 0) build = (int)v.dwBuildNumber;
  }
  // (the first window not made yet: as it is to be shown)
  if (first_held()) return mb_first_corner(build, mb_host_full_screen(), &first_said);
  if (!ws->h) return 0;
  // (an embedded surface as before: the host window's corners)
  int frameless = (ws->panel || ws->borderless || ws->clear) && !ws->is_embedded_child && !ws->is_embedded_texture;
  return mb_win_corner_reported(build, frameless, IsZoomed(ws->h) != 0, ws->full_screen, ws->corner_radius,
                                mb_render_composed(win_active));
}

// Each corner (@hostapi.window_corner_at): all alike.
double mb_host_window_corner_at(int k) {
  (void)k;
  return mb_host_window_corner();
}

// The display's corner `k` where the window reaches it (@hostapi.display_corner_at): the window's frame's.
double mb_host_display_corner_at(int k) { return mb_host_window_corner_at(k); }

int32_t mb_host_start_file_drag(const uint8_t *paths_nul, int32_t paths_len, int32_t count,
                                const uint8_t *icon_png, int32_t icon_len) {
  (void)icon_png; (void)icon_len;
  if (!file_drag_ole_ready || win_active < 0 || !ws->h || !IsWindow(ws->h) || ws->closing) return 0;
  if (!((ws->mouse_captured_mask & 1) && (GetKeyState(VK_LBUTTON) & 0x8000)) &&
      !(ws->right_down && (GetKeyState(VK_RBUTTON) & 0x8000))) return 0;
  WinFileDrag *drag = win_file_drag(paths_nul, paths_len, count);
  if (!drag) return 0;
  if (GetCapture()) ReleaseCapture();
  win_reconcile_right_down(0);
  DWORD effect = DROPEFFECT_NONE;
  HRESULT hr = DoDragDrop(&drag->data, &drag->source, DROPEFFECT_COPY, &effect);
  drag_release(&drag->data);
  return hr == DRAGDROP_S_DROP || hr == DRAGDROP_S_CANCEL;
}

// The press under way moves the window (the app's top row), as the title bar's would (Windows' own move, its snapping
// at the screen's edges among it); the second press of a double click there, the first one the window's too, what the
// title bar's double click does: maximized, or back as it was.
// (acts on `win_active` during a pointer press; framework overlays are click-through WS_EX_TRANSPARENT and never receive pointer presses)
void mb_host_window_drag(void) {
  DWORD now = GetTickCount();
  POINT at = {0, 0};
  // (a finger's: where it is, not the cursor, which it does not move; a mouse press's: the down message's own
  // screen point captured before focus/UI callbacks so fast press+move is still compared against press origin A)
  if (event_by == 1) {
    at = ws->touch_screen;
  } else if (ws->has_drag_down_at) {
    at = ws->drag_down_at;
  } else if (!GetCursorPos(&at)) {
    ws->drag_state = MB_WIN_DRAG_IDLE;
    return;
  }
  if (ws->drag_time && now - ws->drag_time <= GetDoubleClickTime() &&
      abs(at.x - ws->drag_at.x) <= GetSystemMetrics(SM_CXDOUBLECLK) / 2 &&
      abs(at.y - ws->drag_at.y) <= GetSystemMetrics(SM_CYDOUBLECLK) / 2) {
    ws->drag_time = 0;
    ws->drag_state = MB_WIN_DRAG_IDLE;
    if (!mb_win_should_dblclick_zoom(ws->is_embedded_child, ws->panel, ws->no_activate_on_press)) return;
    HWND child = ws->h;
    HWND orig_target = (embed_mode && child) ? GetAncestor(child, GA_ROOT) : child;
    if (!orig_target) orig_target = child;
    ReleaseCapture();
    if (child) {
      int child_ok = IsWindow(child) != 0;
      int slot_ok = child_ok && win_of(child) >= 0;
      int target_ok = orig_target && IsWindow(orig_target) != 0;
      HWND cur_target = child_ok ? (embed_mode ? GetAncestor(child, GA_ROOT) : child) : NULL;
      if (!cur_target && child_ok) cur_target = child;
      if (mb_win_drag_target_still_valid(child_ok, slot_ok, target_ok, cur_target == orig_target)) {
        win_act(orig_target, mb_win_act_syscommand(2, IsZoomed(orig_target) != 0));
      }
    }
    return;
  }
  ws->drag_time = now;
  ws->drag_at = at;
  ws->drag_state = MB_WIN_DRAG_IDLE;
  if (event_by == 1) {
    // (a maximized window stays: its title bar's drag would make it as it was first)
    HWND target = (embed_mode && ws->h) ? GetAncestor(ws->h, GA_ROOT) : ws->h;
    if (target && !IsZoomed(target)) {
      ws->touch_moving = 1;
      ws->touch_move_from = at;
      GetWindowRect(target, &ws->touch_move_rect);
    }
    return;
  }
  if (!ws->h) return;
  {
    HWND target = embed_mode ? GetAncestor(ws->h, GA_ROOT) : ws->h;
    if (!target) target = ws->h;
    if (mb_win_embed_drag_should_defer(embed_mode, target == ws->h)) {
      ws->drag_state = MB_WIN_DRAG_PENDING;
      return;
    }
  }
  ws->drag_state = MB_WIN_DRAG_QUEUED;
  ws->drag_gen++;
  if (!PostMessageW(ws->h, WM_MB_DRAG, (WPARAM)ws->drag_gen, MAKELPARAM(at.x, at.y))) {
    ws->drag_state = MB_WIN_DRAG_IDLE;
  }
}

// The window's own buttons, the app's in an inset window (@hostapi.window_act): minimized, maximized or back as it was,
// closed as its close button closes it (put away to the notification area: win_life.h).
void mb_host_window_act(int32_t what) {
  if (win_slot_is_overlay(win_active)) return;
  if (first_held()) {
    mb_first_said_act(&first_said, what);
    return;
  }
  // (the first's, acted on now: how it was said before it was made to be first shown is past)
  if (win_active == 0) first_show_cmd = 0;
  if (!ws->h) return;
  if (what == 1 && win_active == 0 && win_minimize_to_tray()) return;
  if (what == 1 || what == 2) win_act(ws->h, mb_win_act_syscommand(what, IsZoomed(ws->h) != 0));
  else if (what == 3) PostMessageW(ws->h, WM_CLOSE, 0, 0);
}

// Whether the window is maximized now (@hostapi.window_zoomed).
int32_t mb_host_window_zoomed(void) {
  if (first_held()) return mb_first_show(&first_said, mb_host_full_screen()) == MB_SHOW_ZOOMED;
  return ws->h && IsZoomed(ws->h) ? 1 : 0;
}

// Where the app draws the window's maximize button this frame, in points (@hostapi.window_snap): hit there as the
// title bar's own (WM_NCHITTEST); w 0, none.
void mb_host_window_snap(double x, double y, double w, double h) {
  if (w <= 0 || h <= 0) {
    ws->snap_pt[0] = 0;
    ws->snap_pt[1] = 0;
    ws->snap_pt[2] = 0;
    ws->snap_pt[3] = 0;
    if (!ws->snap_held) snap_set(0);
    return;
  }
  ws->snap_pt[0] = x;
  ws->snap_pt[1] = y;
  ws->snap_pt[2] = w;
  ws->snap_pt[3] = h;
}

// How the pointer stands on it, which the host has (@hostapi.window_snap_state).
int32_t mb_host_window_snap_state(void) { return ws->snap_state; }

// The pointer's shape (@hostapi.set_cursor), shown at once where it is over the window.
// The number on the app's icon (@hostapi.set_badge): its taskbar button's overlay (win_notify.cpp).
void mb_host_set_badge(int32_t n) {
  int clamped = n > 0 ? n : 0;
  badge_now_app = clamped;
  if (clamped == 0 && !badge_worker_started) return;
  badge_worker_started = 1;
  for (int k = 0; k < MB_WINS; k++) {
    HWND h = win_slots[k].h;
    if (win_has_taskbar_button(k, h)) mb_win_badge(h, clamped);
  }
}
// The keys held now (@hostapi.mods_held), as a key's are told.
int32_t mb_host_mods_held(void) { return mods_told(); }

int mb_win_key_types(uint32_t vk, int32_t *mods) {
  *mods = mods_now();
  return mb_win_altgr_char(vk, *mods) != 0;
}

// Physical non-modifier keys currently held down (@hostapi.non_mod_keys_held), independent of IME text consumption.
int32_t mb_host_non_mod_keys_held(void) {
  int32_t total = 0;
  for (int k = 0; k < MB_WINS; k++) {
    if (win_slot_live(&win_slots[k])) total += mb_non_mod_keys_count(&win_slots[k].phys_non_mod_keys);
  }
  return total;
}

// Monotonic physical non-modifier key-down counter (@hostapi.non_mod_key_down_seq).
int32_t mb_host_non_mod_key_down_seq(void) {
  return mb_non_mod_seq_get(&win_non_mod_key_down_seq);
}

void mb_host_set_cursor(int32_t kind) {
  ws->cursor_kind = kind;
  POINT p;
  if (ws->h && GetCursorPos(&p) && WindowFromPoint(p) == ws->h) {
    HCURSOR page = (ScreenToClient(ws->h, &p) && ws->scale > 0.0 &&
                    mb_win_route_should_try_views(ws->mouse_captured_mask, ws->right_down))
                       ? (HCURSOR)mb_views_cursor(p.x / ws->scale, (p.y - ws->top_inset_px) / ws->scale)
                       : NULL;
    SetCursor(page ? page : LoadCursor(NULL, cursor_name(kind)));
  }
}

// The system's own hover tip (@hostapi.system_tip): the window's tooltip control's tool over the box (win_system_tip.h).
void mb_host_system_tip(const char *text, int64_t len, double x, double y, double w, double h) {
  if (first_held()) {
    free(first_tip);
    first_tip = NULL;
    first_tip_len = 0;
    if (text && len > 0 && (first_tip = (char *)malloc((size_t)len))) {
      memcpy(first_tip, text, (size_t)len);
      first_tip_len = len;
    }
    first_tip_box[0] = x, first_tip_box[1] = y, first_tip_box[2] = w, first_tip_box[3] = h;
    mb_first_said_put(&first_said, MB_SAID_TIP);
    return;
  }
  if (!ws->h) return;
  double scale = ws->scale > 0 ? ws->scale : 1.0;
  mb_win_tip_set(&ws->tip, ws->h, scale, text, len, x, y, w, h, ws->top_inset_px);
}

// What the app said of its first window before it was made (first_held), done as mb_host_run makes and shows it, in
// the order it was said (first_window.h): where it is, centred, full screen, its level and whether the mouse goes
// through it before it is shown (`after` 0: `show` its show command, returned as it is to be: none zoomed or
// minimized where it is full screen); minimized / zoomed / closed and its tip after the run's start (1), a minimized or
// zoomed one owed while it is held or hidden till it is first shown (mb_host_window_show).
static int first_said_done(int after, int show) {
  // (nothing said before the window was made: nothing done, its show command as the run has it)
  if (!after && first_said.n == 0 && first_said.shown_as == MB_SHOW_AS_PLACED) return show;
  int due[MB_SAID_KINDS], n = mb_first_said_due(&first_said, after, due);
  for (int k = 0; k < n; k++) {
    switch (due[k]) {
      case MB_SAID_FRAME:
        mb_host_window_set_frame(0, first_frame_box[0], first_frame_box[1], first_frame_box[2], first_frame_box[3]);
        break;
      case MB_SAID_CENTER: center_hwnd(hwnd); break;
      case MB_SAID_FULL_SCREEN:
        if (first_full_screen_said) mb_host_set_full_screen(1);
        break;
      case MB_SAID_LEVEL: mb_host_window_set_level(0, first_level_said); break;
      case MB_SAID_IGNORES_MOUSE: mb_host_window_set_ignores_mouse(0, first_ignores_said); break;
      case MB_SAID_HIT_RECTS: mb_host_window_set_hit_rects(0, first_hit_rects_said, first_hit_rects_count); break;
      case MB_SAID_EXCLUDE_CAPTURE:
        (void)mb_host_window_set_exclude_from_capture(0, first_exclude_capture_said);
        break;
      case MB_SAID_CLOSE: mb_host_window_act(3); break;
      case MB_SAID_TIP:
        mb_host_system_tip(first_tip, first_tip_len, first_tip_box[0], first_tip_box[1], first_tip_box[2],
                           first_tip_box[3]);
        break;
    }
  }
  // (how it is first shown, one show command whichever way it is first shown: minimized or zoomed as said, the last
  // said; full screen said, normal over a zoomed or minimized place; else as it was last left. Hidden as the run makes
  // it: kept for the first bring_back, win_life.h)
  if (!after) {
    int as = mb_first_show(&first_said, first_full_screen_said && mb_first_said_has(&first_said, MB_SAID_FULL_SCREEN));
    if (as == MB_SHOW_MINIMIZED) show = SW_SHOWMINIMIZED;
    else if (as == MB_SHOW_ZOOMED) show = SW_SHOWMAXIMIZED;
    else if (as == MB_SHOW_NORMAL && (show == SW_SHOWMAXIMIZED || show == SW_SHOWMINIMIZED || show == SW_MINIMIZE ||
                                      show == SW_MAXIMIZE))
      show = SW_SHOWNORMAL;
    first_show_cmd = window_hidden && (as != MB_SHOW_AS_PLACED || show == SW_SHOWMAXIMIZED) ? show : 0;
  }
  if (after) {
    free(first_tip);
    first_tip = NULL;
    free(first_hit_rects_said);
    first_hit_rects_said = NULL;
    first_hit_rects_count = 0;
    memset(&first_said, 0, sizeof first_said);
  }
  return show;
}

// Windows' transparency effects (Settings > Personalization > Colors) turned off: glass drawn solid.
int32_t mb_host_reduce_transparency(void) {
  DWORD v = 1, n = sizeof v;
  if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                   L"EnableTransparency", RRF_RT_REG_DWORD, NULL, &v, &n) != ERROR_SUCCESS)
    return 0;
  return v == 0;
}

// Windows' high contrast (Settings > Accessibility > Contrast themes) on: lines and quiet words drawn stronger.
int32_t mb_host_increase_contrast(void) {
  HIGHCONTRASTW hc = {sizeof hc};
  if (!SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof hc, &hc, 0)) return 0;
  return (hc.dwFlags & HCF_HIGHCONTRASTON) ? 1 : 0;
}

// Narrator registry watch & cached screen-reader state (zero per-frame syscalls when armed):
// Level 0 = unarmed, 1 = HKCU\Software\Microsoft (NAME only, non-recursive),
// 2 = HKCU\Software\Microsoft\Narrator (NAME|LAST_SET, subtree),
// 3 = HKCU\Software\Microsoft\Narrator\NoRoam (NAME|LAST_SET, non-recursive).
static HKEY win_narrator_key = NULL;
static int win_narrator_level = 0;
static int win_narrator_armed = 0;
static volatile LONG win_narrator_fired = 0;
static int win_sr_cached = -1;
static uintptr_t win_narrator_gen = 0;
static HANDLE win_narrator_event = NULL;
static HANDLE win_narrator_wait = NULL;

static void win_sr_invalidate(void) { win_sr_cached = -1; }
static void win_sr_refresh(int rearm_watch);

static int win_narrator_claim_ui(void) {
  if (InterlockedCompareExchange(&win_narrator_fired, 0, 1) != 1) return 0;
  win_narrator_armed = 0;
  win_sr_refresh(1);
  return 1;
}

static void win_sr_wake(void *arg) {
  // Drop stale callbacks queued from a previously closed ancestor key generation.
  if ((uintptr_t)arg != win_narrator_gen) return;
  if (win_narrator_claim_ui()) {
    mb_host_request_frame();
  }
}

static void CALLBACK win_narrator_cb(PVOID param, BOOLEAN timed_out) {
  (void)timed_out;
  InterlockedExchange(&win_narrator_fired, 1);
  mb_app_call(win_sr_wake, param);
}

static void win_narrator_close_key(void) {
  win_narrator_gen++;
  if (win_narrator_wait) {
    UnregisterWaitEx(win_narrator_wait, INVALID_HANDLE_VALUE);
    win_narrator_wait = NULL;
  }
  if (win_narrator_key) {
    RegCloseKey(win_narrator_key);
    win_narrator_key = NULL;
  }
  if (win_narrator_event) {
    CloseHandle(win_narrator_event);
    win_narrator_event = NULL;
  }
  win_narrator_level = 0;
  win_narrator_armed = 0;
  InterlockedExchange(&win_narrator_fired, 0);
}

static int win_narrator_probe_key(HKEY *out_key) {
  HKEY k = NULL;
  if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Narrator\\NoRoam", 0, KEY_NOTIFY, &k) ==
      ERROR_SUCCESS) {
    *out_key = k;
    return 3;
  }
  if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Narrator", 0, KEY_NOTIFY, &k) == ERROR_SUCCESS) {
    *out_key = k;
    return 2;
  }
  if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft", 0, KEY_NOTIFY, &k) == ERROR_SUCCESS) {
    *out_key = k;
    return 1;
  }
  *out_key = NULL;
  return 0;
}

// Always called on the persistent UI main thread (MSDN binds async RegNotifyChangeKeyValue to the calling thread).
// Loops up to 4 steps to close any TOCTOU gap between probing and arming when Narrator keys are created mid-arm.
static void win_narrator_arm_on_ui(void) {
  for (int step = 0; step < 4; step++) {
    HKEY cand = NULL;
    int target_level = win_narrator_probe_key(&cand);
    if (target_level == 0) {
      win_narrator_close_key();
      return;
    }
    if (!win_narrator_key || target_level != win_narrator_level) {
      win_narrator_close_key();
      win_narrator_key = cand;
      win_narrator_level = target_level;
    } else {
      RegCloseKey(cand);
    }
    if (!win_narrator_event) {
      win_narrator_event = CreateEventW(NULL, FALSE, FALSE, NULL);
      if (!win_narrator_event) {
        win_narrator_close_key();
        return;
      }
    }
    if (!win_narrator_wait) {
      if (!RegisterWaitForSingleObject(&win_narrator_wait, win_narrator_event, win_narrator_cb,
                                       (PVOID)win_narrator_gen, INFINITE, WT_EXECUTEDEFAULT)) {
        win_narrator_wait = NULL;
        win_narrator_close_key();
        return;
      }
    }
    BOOL subtree = (win_narrator_level == 2) ? TRUE : FALSE;
    DWORD filter = (win_narrator_level == 1) ? REG_NOTIFY_CHANGE_NAME
                                             : (REG_NOTIFY_CHANGE_LAST_SET | REG_NOTIFY_CHANGE_NAME);
    InterlockedExchange(&win_narrator_fired, 0);
    if (RegNotifyChangeKeyValue(win_narrator_key, subtree, filter, win_narrator_event, TRUE) != ERROR_SUCCESS) {
      win_narrator_close_key();
      return;
    }
    // Re-probe immediately after arming to close any TOCTOU window where a deeper key appeared before arming.
    if (win_narrator_level < 3) {
      HKEY deeper = NULL;
      int deeper_level = win_narrator_probe_key(&deeper);
      if (deeper) RegCloseKey(deeper);
      if (deeper_level > win_narrator_level) {
        win_narrator_close_key();
        continue;
      }
    }
    win_narrator_armed = 1;
    return;
  }
  win_narrator_armed = (win_narrator_key != NULL) ? 1 : 0;
}

static void win_sr_refresh(int rearm_watch) {
  if (rearm_watch || !win_narrator_armed) {
    win_narrator_arm_on_ui();
  }
  BOOL sr = FALSE;
  if (SystemParametersInfoW(SPI_GETSCREENREADER, 0, &sr, 0) && sr) {
    win_sr_cached = 1;
    return;
  }
  DWORD running = 0, n = sizeof running;
  if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Narrator\\NoRoam", L"RunningState", RRF_RT_REG_DWORD, NULL,
                   &running, &n) == ERROR_SUCCESS &&
      running != 0) {
    win_sr_cached = 1;
    return;
  }
  win_sr_cached = 0;
}

// Whether a Windows screen reader is active (@hostapi.screen_reader_on): checks SPI_GETSCREENREADER (NVDA/JAWS)
// or Narrator's NoRoam\RunningState DWORD; cached for zero per-frame overhead when armed, with self-healing fallback.
int32_t mb_host_screen_reader_on(void) {
  if (!win_narrator_claim_ui() && (!win_narrator_armed || win_sr_cached < 0)) {
    win_sr_refresh(0);
  }
  return win_sr_cached > 0 ? 1 : 0;
}

int32_t mb_host_thermal_cause(void) { return mb_render_is_software_fallback() ? 8 : 0; }

// No OS thermal throttling signal on Windows; returns 1 while running on emergency WARP software fallback or TDR
// backoff so glass switches immediately to solid fill (keeping CPU WARP responsive until hardware GPU recovers).
// (@hostapi.thermal_throttled: the device drawing in software, win_render.cpp mb_render_is_software_fallback; `ui`
// draws glass solid by it, asking as each frame begins. Said on the log as it changes.)
int32_t mb_host_thermal_throttled(void) {
  static int said = 0;  // (a device on a GPU says nothing: said as it turns 1, and back to 0)
  int on = mb_host_thermal_cause() != 0;
  if (on != said) {
    said = on;
    fprintf(stderr, "win: thermal_throttled=%d (the device %s: glass drawn %s)\n", on,
            on ? "draws in software" : "draws on a GPU or as asked", on ? "solid" : "as the app draws it");
    fflush(stderr);
  }
  return on;
}

// The CPU's time the whole process has had, every thread's (@hostapi.cpu_ms: INVAR_PROBE's share of a CPU), in ms.
double mb_host_cpu_ms(void) {
  FILETIME made, ended, kernel, user;
  if (!GetProcessTimes(GetCurrentProcess(), &made, &ended, &kernel, &user)) return -1;
  ULARGE_INTEGER k = {.LowPart = kernel.dwLowDateTime, .HighPart = kernel.dwHighDateTime};
  ULARGE_INTEGER u = {.LowPart = user.dwLowDateTime, .HighPart = user.dwHighDateTime};
  return (double)(k.QuadPart + u.QuadPart) / 10000.0;
}

// The CPU time of the calling thread (@hostapi.thread_cpu_ms), in ms (-1: unsupported).
double mb_host_thread_cpu_ms(void) {
  FILETIME create, exit, kernel, user;
  if (!GetThreadTimes(GetCurrentThread(), &create, &exit, &kernel, &user)) return -1.0;
  ULARGE_INTEGER k = {.LowPart = kernel.dwLowDateTime, .HighPart = kernel.dwHighDateTime};
  ULARGE_INTEGER u = {.LowPart = user.dwLowDateTime, .HighPart = user.dwHighDateTime};
  return (double)(k.QuadPart + u.QuadPart) / 10000.0;
}

// The calling thread's context switches and page faults (@hostapi.thread_rusage): not said here (0).
int mb_host_thread_rusage_n(double *out, int32_t cap) {
  (void)out;
  (void)cap;
  return 0;
}

// Legacy 3-slot C ABI wrapper (@hostapi.thread_rusage).
int mb_host_thread_rusage(double *out) { return mb_host_thread_rusage_n(out, 3); }

// (the thread's runqueue wait, @hostapi.thread_run_delay_ms: Linux and Android's schedstat alone say it)
double mb_host_thread_run_delay_ms(void) { return -1.0; }

// The display's refresh rate in Hz (@hostapi.display_hz; 0: unknown).
double mb_host_display_hz(void) {
  double period = display_period();
  return period > 0.0 ? 1000.0 / period : 0.0;
}

// (the system's idle seconds: hostapi::system_idle_seconds, any thread; win_idle.h)
double mb_host_system_idle_seconds(void) { return mb_win_system_idle_seconds(); }

double mb_host_mem_bytes(void) {
  PROCESS_MEMORY_COUNTERS_EX pmc = {sizeof pmc};
  if (!K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&pmc, sizeof pmc)) return 0;
  return (double)pmc.PrivateUsage;
}


// A sign-in in the browser that comes back here (host_native.pion `browser_login`): win_browser_login.c.

// Files picked (pick.pion) and let go on the window (drop.pion): win_files.h.

// The gallery (gallery.pion): none on this host; no photo of it picked.
int32_t mb_host_gallery_access(void) { return -1; }
void mb_host_gallery_ask(void) {}
int32_t mb_host_gallery_answers(void) { return 0; }
int32_t mb_host_gallery_read(void) { return 0; }
int32_t mb_host_gallery_read_state(int32_t id) { (void)id; return -1; }
moonbit_string_t mb_host_gallery_read_rows(int32_t id) { (void)id; return moonbit_make_string_raw(0); }
void mb_host_gallery_read_end(int32_t id) { (void)id; }
int32_t mb_host_pick_photo(moonbit_string_t src) { (void)src; return 0; }

// Native views over the canvas: win_views.cpp. PDFs (host_native.pion): win_image.cpp, Windows.Data.Pdf's. (Saving a
// file: at the end, with keep.pion's.)
int32_t mb_host_save_file(moonbit_string_t name, moonbit_bytes_t data);  // below, with keep.pion's

// ---------------------------------------------------------------------------
// Files kept (keep.pion) and saved (save_file): into the Downloads known folder (INVAR_DOWNLOADS_DIR instead, for
// scripted runs), either way (no save dialog yet); a name taken gets " (2)", " (3)"… before its extension. Written at
// once, so each keep is answered as it starts.
#include <shlobj.h>
#include <knownfolders.h>
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "uuid.lib")

// A file shown chosen in its folder in Explorer (@hostapi.reveal_file: Reveal in Explorer), or whether that can be
// done here (go 0): it can. Synchronous existence check stays by contract so missing files return 0 immediately; the
// Explorer/Shell COM work runs on the shared serial STA launch worker (with URL launches) so the UI thread never
// blocks. Scripted runs (INVAR_SCRIPT, INVAR_DRIVE, INVAR_DRIVE_B64) log alone (its path, the line as it is); any other
// logs how long its path is (reveal-file: path=<n>, UTF-16 code units), as the log is a file kept on the device
// (win_logs.h) and a file's name is the person's.
int32_t mb_host_reveal_file(moonbit_string_t s, int32_t go) {
  if (!go) return 1;
  int n = Moonbit_array_length(s);
  if (n <= 0) return 0;
  WCHAR *w = (WCHAR *)malloc(((size_t)n + 1) * sizeof(WCHAR));
  memcpy(w, s, (size_t)n * sizeof(WCHAR));
  w[n] = 0;
  for (int i = 0; i < n; i++) if (w[i] == L'/') w[i] = L'\\';
  int ok = 0;
  if (GetFileAttributesW(w) != INVALID_FILE_ATTRIBUTES) {
    if (invar_getenv("INVAR_SCRIPT") || invar_getenv("INVAR_DRIVE") || invar_getenv("INVAR_DRIVE_B64")) {
      mb_host_log(s);
      ok = 1;
    } else {
      char said[48];
      int k = snprintf(said, sizeof said, "reveal-file: path=%d", n);
      fprintf(stdout, "%s\n", said);
      fflush(stdout);
      mb_win_log_utf8(said, (size_t)k);
      ok = mb_win_reveal_file(w);
    }
  }
  free(w);
  return ok;
}

// where downloads go: INVAR_DOWNLOADS_DIR, else the Downloads known folder; made if it is not there
static int keep_dir(wchar_t *dir) {
  const wchar_t *over = invar_wgetenv(L"INVAR_DOWNLOADS_DIR");
  if (over && *over) {
    lstrcpynW(dir, over, MAX_PATH);
  } else {
    PWSTR p = NULL;
    if (FAILED(SHGetKnownFolderPath(&FOLDERID_Downloads, 0, NULL, &p))) return 0;
    lstrcpynW(dir, p, MAX_PATH);
    CoTaskMemFree(p);
  }
  CreateDirectoryW(dir, NULL);
  return 1;
}

// the app's name for a file made safe for a folder (no separators or reserved characters, never empty)
static void keep_safe(moonbit_string_t name, wchar_t *n) {
  int len = Moonbit_array_length(name), k = 0;
  for (int i = 0; i < len && k < 200; i++) {
    wchar_t ch = (wchar_t)name[i];
    n[k++] = (ch < 32 || wcschr(L"\\/:*?\"<>|", ch)) ? L'_' : ch;
  }
  n[k] = 0;
  if (k == 0 || !wcscmp(n, L".") || !wcscmp(n, L"..")) lstrcpynW(n, L"file", MAX_PATH);
}

// the i-th name tried in `dir` for `n`: n, then "base (2).ext"…
static void keep_name(const wchar_t *dir, const wchar_t *n, int i, wchar_t *out) {
  wchar_t base[MAX_PATH], ext[MAX_PATH] = {0};
  lstrcpynW(base, n, MAX_PATH);
  wchar_t *dot = wcsrchr(base, L'.');
  if (dot && dot != base) {
    lstrcpynW(ext, dot, MAX_PATH);
    *dot = 0;
  }
  if (i == 1) _snwprintf(out, MAX_PATH, L"%ls\\%ls", dir, n);
  else _snwprintf(out, MAX_PATH, L"%ls\\%ls (%d)%ls", dir, base, i, ext);
  out[MAX_PATH - 1] = 0;
}

static int keep_put(HANDLE f, const char *b, DWORD left) {
  DWORD put = 0;
  while (left > 0) {
    if (!WriteFile(f, b, left, &put, NULL)) return 0;
    b += put;
    left -= put;
  }
  return 1;
}

int32_t mb_host_save_file(moonbit_string_t name, moonbit_bytes_t data) {
  wchar_t dir[MAX_PATH], n[MAX_PATH], path[MAX_PATH];
  if (!keep_dir(dir)) return 0;
  keep_safe(name, n);
  for (int i = 1; i < 10000; i++) {
    keep_name(dir, n, i, path);
    HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) {
      if (GetLastError() == ERROR_FILE_EXISTS) continue;
      return 0;
    }
    int ok = keep_put(f, (const char *)data, (DWORD)Moonbit_array_length(data));
    CloseHandle(f);
    if (!ok) DeleteFileW(path);
    return ok;
  }
  return 0;
}

// each keep: its state (0 keeping, 1 kept, 2 called off, -1 failed), its name, its part file in the temporary
// directory while its bytes come, where it went; way 4's (pick_save_path) no part file, its ask a node of its own while
// the dialog asks. Heap-allocated and refcounted so table growth never moves a node and all file I/O (including
// cross-volume copy in MoveFileExW) runs under per-keep `io_mu` outside `g_keep_mu`.
typedef struct {
  SRWLOCK io_mu;
  int refcount;
  int state;
  int finishing;
  int ended;
  int is_save_path;
  HANDLE part;
  wchar_t name[MAX_PATH], tmp[MAX_PATH], where[MAX_PATH];
  win_save_ask *ask;
} win_keep;
static SRWLOCK g_keep_mu = SRWLOCK_INIT;
static win_keep **keeps;
static int nkeeps = 1;  // ids from 1

static win_keep *keep_of_locked(int32_t id) { return id > 0 && id < nkeeps ? keeps[id] : NULL; }

static win_keep *keep_retain_locked(int32_t id) {
  win_keep *k = keep_of_locked(id);
  if (k) k->refcount++;
  return k;
}

static void keep_release(win_keep *k) {
  if (!k) return;
  AcquireSRWLockExclusive(&g_keep_mu);
  int dead = --k->refcount == 0;
  ReleaseSRWLockExclusive(&g_keep_mu);
  if (!dead) return;
  if (k->part != INVALID_HANDLE_VALUE) CloseHandle(k->part);
  if (k->tmp[0]) DeleteFileW(k->tmp);
  free(k);
}

// (only a part file this keep made itself is ever deleted: `tmp` is empty where none was made; called under `k->io_mu`)
static void keep_drop_io(win_keep *k) {
  if (k->part != INVALID_HANDLE_VALUE) CloseHandle(k->part);
  k->part = INVALID_HANDLE_VALUE;
  if (k->tmp[0]) DeleteFileW(k->tmp);
  k->tmp[0] = 0;
}

// way 4's answer, once the dialog's thread has given it, taken into the keep (called under `g_keep_mu`)
static void keep_save_sync(win_keep *k) {
  if (!k->ask || k->state != 0) return;
  LONG st = save_ask_take(k->ask, k->where, MAX_PATH);
  if (st == 0) return;
  k->state = (int)st;
  if (st != 1) k->where[0] = 0;
  save_ask_drop(k->ask);
  k->ask = NULL;
}

// Way 4 (@hostapi.pick_save_path): only where to save, nothing made, opened or written at the path. Scripted
// (INVAR_DOWNLOADS_DIR): that folder and the name, at once; else IFileSaveDialog on its own thread (win_files.h).
static void keep_save_path(win_keep *k) {
  k->part = INVALID_HANDLE_VALUE;
  k->tmp[0] = 0;
  const wchar_t *over = invar_wgetenv(L"INVAR_DOWNLOADS_DIR");
  if (over && *over) {
    AcquireSRWLockExclusive(&g_keep_mu);
    k->state = save_ask_scripted(over, k->name, k->where, MAX_PATH) ? 1 : -1;
    ReleaseSRWLockExclusive(&g_keep_mu);
    ws->want_frame = 1;
    return;
  }
  win_save_ask *ask = save_ask_new(k->name, mb_app_wake);
  if (!ask || !save_ask_start(ask)) {
    save_ask_drop(ask);
    AcquireSRWLockExclusive(&g_keep_mu);
    k->state = -1;
    ReleaseSRWLockExclusive(&g_keep_mu);
    return;
  }
  AcquireSRWLockExclusive(&g_keep_mu);
  if (k->ended) {
    ReleaseSRWLockExclusive(&g_keep_mu);
    save_ask_drop(ask);
    return;
  }
  k->ask = ask;
  ReleaseSRWLockExclusive(&g_keep_mu);
}

int32_t mb_host_keep_begin(moonbit_string_t name, moonbit_string_t mime, int32_t way) {
  (void)mime;
  win_keep *k = calloc(1, sizeof *k);
  if (!k) return 0;
  InitializeSRWLock(&k->io_mu);
  k->refcount = 2;  // 1 for table, 1 for local init
  k->part = INVALID_HANDLE_VALUE;
  k->is_save_path = (way == 4);
  keep_safe(name, k->name);
  AcquireSRWLockExclusive(&g_keep_mu);
  win_keep **grown = realloc(keeps, sizeof(win_keep *) * (size_t)(nkeeps + 1));
  if (!grown) {
    ReleaseSRWLockExclusive(&g_keep_mu);
    k->refcount = 1;
    keep_release(k);
    return 0;
  }
  keeps = grown;
  int id = nkeeps++;
  keeps[id] = k;
  ReleaseSRWLockExclusive(&g_keep_mu);
  if (way == 4) {
    keep_save_path(k);
    keep_release(k);
    return id;
  }
  AcquireSRWLockExclusive(&k->io_mu);
  wchar_t t[MAX_PATH];
  DWORD tn = GetTempPathW(MAX_PATH, t);
  // (a new part file of its own, keep_stage.h: never over, nor through, a file or link already at its name)
  k->part = tn > 0 && tn < MAX_PATH
                ? mb_keep_stage_open_w(t, (unsigned long)GetCurrentProcessId(), id, k->tmp, MAX_PATH)
                : INVALID_HANDLE_VALUE;
  if (k->part == INVALID_HANDLE_VALUE) k->tmp[0] = 0;
  int opened = k->part != INVALID_HANDLE_VALUE;
  ReleaseSRWLockExclusive(&k->io_mu);
  if (!opened) {
    AcquireSRWLockExclusive(&g_keep_mu);
    if (k->state == 0) k->state = -1;
    ReleaseSRWLockExclusive(&g_keep_mu);
  }
  keep_release(k);
  return id;
}

int32_t mb_host_keep_append(int32_t id, moonbit_bytes_t data) {
  AcquireSRWLockExclusive(&g_keep_mu);
  win_keep *k = keep_retain_locked(id);
  int ok_state = k && !k->ended && !k->finishing && !k->is_save_path && k->state == 0;
  ReleaseSRWLockExclusive(&g_keep_mu);
  if (!ok_state) {
    keep_release(k);
    return 0;
  }
  AcquireSRWLockExclusive(&k->io_mu);
  int wrote = 0;
  if (k->part != INVALID_HANDLE_VALUE) {
    wrote = keep_put(k->part, (const char *)data, (DWORD)Moonbit_array_length(data));
    if (!wrote) keep_drop_io(k);
  }
  ReleaseSRWLockExclusive(&k->io_mu);
  if (!wrote) {
    AcquireSRWLockExclusive(&g_keep_mu);
    if (k->state == 0) k->state = -1;
    ReleaseSRWLockExclusive(&g_keep_mu);
  }
  keep_release(k);
  return wrote ? 1 : 0;
}

// finished: the part file moved into Downloads under a name not taken (a copy across volumes); all file I/O runs
// under per-keep `io_mu` outside `g_keep_mu` so render-thread `kept()` never blocks on cross-volume copy.
void mb_host_keep_finish(int32_t id) {
  AcquireSRWLockExclusive(&g_keep_mu);
  win_keep *k = keep_retain_locked(id);
  if (!k || k->ended || k->finishing || k->is_save_path || k->state != 0) {
    ReleaseSRWLockExclusive(&g_keep_mu);
    keep_release(k);
    return;
  }
  k->finishing = 1;
  ReleaseSRWLockExclusive(&g_keep_mu);
  AcquireSRWLockExclusive(&k->io_mu);
  wchar_t kept_where[MAX_PATH] = {0};
  int moved = 0;
  if (k->part != INVALID_HANDLE_VALUE) {
    CloseHandle(k->part);
    k->part = INVALID_HANDLE_VALUE;
    wchar_t dir[MAX_PATH];
    if (k->tmp[0] && keep_dir(dir)) {
      for (int i = 1; i < 10000; i++) {
        keep_name(dir, k->name, i, kept_where);
        if (GetFileAttributesW(kept_where) != INVALID_FILE_ATTRIBUTES) continue;
        if (MoveFileExW(k->tmp, kept_where, MOVEFILE_COPY_ALLOWED)) {
          k->tmp[0] = 0;
          moved = 1;
          break;
        }
        if (GetLastError() != ERROR_ALREADY_EXISTS && GetLastError() != ERROR_FILE_EXISTS) break;
      }
    }
  }
  if (!moved) keep_drop_io(k);
  ReleaseSRWLockExclusive(&k->io_mu);
  AcquireSRWLockExclusive(&g_keep_mu);
  int notify = !k->ended;
  if (notify) {
    if (moved) {
      lstrcpynW(k->where, kept_where, MAX_PATH);
      k->state = 1;
    } else {
      k->where[0] = 0;
      k->state = -1;
    }
  }
  ReleaseSRWLockExclusive(&g_keep_mu);
  keep_release(k);
  if (notify) mb_host_wake_now();
}

int32_t mb_host_keep_state(int32_t id) {
  AcquireSRWLockExclusive(&g_keep_mu);
  win_keep *k = keep_of_locked(id);
  if (k) keep_save_sync(k);
  int32_t st = k ? k->state : -1;
  ReleaseSRWLockExclusive(&g_keep_mu);
  return st;
}

moonbit_string_t mb_host_keep_where(int32_t id) {
  AcquireSRWLockExclusive(&g_keep_mu);
  win_keep *k = keep_of_locked(id);
  if (k) keep_save_sync(k);
  if (!k || k->state != 1) {
    ReleaseSRWLockExclusive(&g_keep_mu);
    return moonbit_make_string_raw(0);
  }
  int n = (int)wcslen(k->where);
  moonbit_string_t s = moonbit_make_string_raw(n);
  memcpy(s, k->where, n * sizeof(uint16_t));
  ReleaseSRWLockExclusive(&g_keep_mu);
  return s;
}

void mb_host_keep_end(int32_t id) {
  win_save_ask *ask_drop = NULL;
  int drop_now = 0;
  AcquireSRWLockExclusive(&g_keep_mu);
  win_keep *k = keep_of_locked(id);
  if (k) {
    keeps[id] = NULL;  // transfer table reference to local `k`
    drop_now = !k->finishing;
    k->ended = 1;
    if (k->state == 0) k->state = -1;
    // (a save dialog still asking: its answer told no one, its node freed by whichever lets go last)
    ask_drop = k->ask;
    k->ask = NULL;
  }
  ReleaseSRWLockExclusive(&g_keep_mu);
  if (ask_drop) save_ask_drop(ask_drop);
  if (k) {
    if (drop_now) {
      AcquireSRWLockExclusive(&k->io_mu);
      keep_drop_io(k);
      ReleaseSRWLockExclusive(&k->io_mu);
    }
    keep_release(k);
  }
}

// Text in a legacy encoding (charset.pion): Windows' code pages by IANA's names (those a reader meets), decoded by
// MultiByteToWideChar (a byte with no mapping: U+FFFD).
#include <wctype.h>
static UINT cs_page(moonbit_string_t charset) {
  static const struct { const wchar_t *name; UINT page; } pages[] = {
    {L"gb18030", 54936}, {L"gbk", 936}, {L"gb2312", 936}, {L"big5", 950}, {L"shift_jis", 932},
    {L"euc-kr", 949}, {L"windows-1252", 1252}, {L"iso-8859-1", 28591}, {L"utf-8", 65001},
  };
  int n = Moonbit_array_length(charset);
  wchar_t name[32];
  if (n <= 0 || n >= 32) return 0;
  for (int i = 0; i < n; i++) name[i] = (wchar_t)towlower((wint_t)charset[i]);
  name[n] = 0;
  for (size_t i = 0; i < sizeof pages / sizeof pages[0]; i++)
    if (!wcscmp(name, pages[i].name)) return pages[i].page;
  return 0;
}

int32_t mb_host_charset_known(moonbit_string_t charset) {
  UINT p = cs_page(charset);
  return p && IsValidCodePage(p) ? 1 : 0;
}

moonbit_string_t mb_host_charset_decode(moonbit_bytes_t data, moonbit_string_t charset) {
  UINT p = cs_page(charset);
  int len = Moonbit_array_length(data);
  if (!p || len == 0) return moonbit_make_string_raw(0);
  int n = MultiByteToWideChar(p, 0, (const char *)data, len, NULL, 0);
  if (n <= 0) return moonbit_make_string_raw(0);
  moonbit_string_t s = moonbit_make_string_raw(n);
  MultiByteToWideChar(p, 0, (const char *)data, len, (wchar_t *)s, n);
  return s;
}
