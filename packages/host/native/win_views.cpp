// Native views over the canvas (host_native.pion's view_*) on Windows: web pages (kind 2) and sites (kind 3) in
// WebView2, the system's own Edge runtime (nothing of Chromium shipped; the SDK's loader is linked in statically).
// Each is hosted as visuals of the DirectComposition tree under the canvas's swap chain (win_render.cpp): the app
// paints a hole (kind 9: transparent, unblended) where one shows and what it paints after the hole draws over it, as
// apple_views.m and NativeViews.java have it. Where WebView2's runtime is not installed (or DirectComposition could
// not be had), view_open answers 0 for kind 2/3 and the app says it cannot show it. INVAR_WEBVIEW2_DIR: a fixed-version
// runtime's folder instead of the installed runtime (one that is not there: as on a machine without it).
//
// Kind 1, a video (or audio) player: native Microsoft Media Foundation (win_player.h: IMFMediaEngine in frame-server
// mode onto a DirectComposition swap chain, IMFSourceReader for off-player frame grabs, native MP4/MOV sample-table
// parser for frame timestamps), with zero WebView2 dependency. The bytes it plays are read through the app
// (view_read_next / view_read_answer), as Android's, Apple's, and Linux's players read theirs.
//
// Kind 4, a stream's picture (its argument the stream's id: @hostapi.stream_layers): no web view, a visual of its own
// that the stream's system video layer is put in (win_stream.cpp mb_stream_attach: a swap chain stretched to the view's
// rect, its pointer over it), shown as the others are through the hole the app paints; it takes no input. Ready at
// once, with or without WebView2.
//
// Every kind of web view (kind 2/3) loads from a host of its own that never reaches the network (https://*.<the app's
// site name>.invalid, its requests taken by WebResourceRequested), as Android's WebView does: a page's HTML from here,
// a site's from the app.
//
// Threads: UI thread owns View state, WebView2 events, and DComp presentation. A player (win_player.h) runs on a thread
// of its own, which tells the UI thread how it stands via mb_app_call.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <windowsx.h>
#include <objbase.h>
#include <shlwapi.h>
#include <shlobj.h>
#include <d3d11.h>
#include <dcomp.h>
#include <wincodec.h>
#include <wrl.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <tlhelp32.h>
#include <wctype.h>
#include <algorithm>
#include <atomic>
#include <climits>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <thread>
#include <string>
#include <vector>
#include "WebView2.h"
#include "invar_env.h"
#include "mini_json.h"  // a browser's settings (view_open kind 5)
#include "url_parts.h"  // a browser's zones (leave_zones)
#include "browser_dialog.h"
#include "browser_settings.h"  // a browser's settings (view_open kind 5)
#include "win_cookie_buf.h"    // pre-open/ephemeral cookie buffer & flush policy
#include "download_guard.h"  // a download its page sets off: cancelled, told only where asked
#include "web_audio_hook.h"
#include "web_host_bridge.h"
#include "win.h"
#include "win_key_codes.h"
#include "data_root.h"  // its pages' WebView2 data folder (make_env)
#include "win_suspend.h"  // mb_win_said_new
#include <new>  // std::nothrow: no std::bad_alloc thrown across the C boundary

#pragma comment(lib, "WebView2LoaderStatic.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "version.lib")
#pragma comment(lib, "windowscodecs.lib")

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

#include "win_web_base.h"

struct WinPlayer;

// A native view over the canvas: a web view's state (kinds 2, 3 and 5; what they all share too), and what the canvas
// needs of it: where it is stacked, its corners and backing, its snapshot, who takes a press on it, a player.
struct View : WebView {
  int sid = 0;  // a stream's picture's (kind 4): the stream's id
  WinPlayer *player = NULL;  // native Media Foundation player (kind 1)
  long long z = 0;  // where it is stacked: over those of a lower z (opened later, or raised later: view_tell 5)
  double r[4] = {0, 0, 0, 0};                // its corners (top left, then round it)
  ComPtr<IDCompositionRectangleClip> round;  // its content cut to its rect, rounded (a corner over 0)
  bool handoff_due = false;
  int handoff_tries = 0;
  // A single pixel stretched under the content and clipped to the same rounded rect. It fills the canvas
  // hole before the first page or video frame, during resize and while the swap chain is being replaced.
  ComPtr<IDCompositionVisual> bg_holder;
  ComPtr<IDCompositionVisual> bg_vis;
  ComPtr<IDCompositionSurface> bg_surf;
  ComPtr<IDCompositionScaleTransform> bg_scale;
  unsigned long bg_drawn = 0;  // the colour (0xRRGGBBFF) in bg_surf
  bool bg_has_surf = false;    // bg_surf drawn and bg_vis's content
  // its picture for snapshots (premultiplied BGRA), being taken
  std::vector<uint8_t> snap;
  int snap_w = 0, snap_h = 0;
  std::string touch = "all";
  // where the app draws what takes a press over it (view_tell 4: x0 y0 x1 y1 …, points): the canvas's there
  std::vector<double> covers;
  // a player's frames' times (view_text 1: ms, comma between; empty, none read), once read
  std::wstring frames;
  bool frames_said = false;
  // a player's (kind 1): its file's type, byte counts, and playback standing
  std::wstring mime;
  double total = -1, given = 0;
  double dur = -1, pos = 0, rate = 1, ahead = 0;
  int playing = 0, vw = 0, vh = 0, drawn = 0, buffering = 0, ended = 0, ready = 0;
  int player_failure = -1;  // -1 other, -4 unsupported or damaged
  ULONGLONG buf_since = 0;  // GetTickCount64 when buffering last turned on (0: not buffering)
  // how it stands (mb_host_view_info) as the app was last told (stood)
  double stood_said[10] = {0};
  int stood_state = 0;
  bool stood_told = false;
};

static std::map<int, bool> win_hidden;  // windows currently hidden or minimized, by wid
static std::set<int> win_preparing;     // windows out of sight being made ready to be shown, by wid (mb_views_prepare)
static int next_vid;
static long long next_z;  // the z the next view opened or raised takes: over all the others
static std::deque<std::pair<int, int>> told;  // (id, state) for the app (mb_views_tell)
static std::deque<std::pair<int, int>> grabs;  // (id, state) of pages grabbed, for the app (mb_views_tell)
static std::deque<int> stoods;  // the views whose standing changed, for the app (mb_views_tell)
static int captured;   // the view a button went down on, until it is up
static int hovered;    // the view the pointer was last in
static int captured_buttons;  // the buttons (embed_flags.h MB_EMBED_BTN_*) down on the captured view

extern "C" int32_t mb_host_view_info(int32_t vid, double *out);

// What the web core asks of the canvas's side: where a view shows, and the app told of it.
static double scale_now(void);
static void apply_place(View *v);
static void apply_visibility(View *v);
static bool should_be_visible(const View *v);
static bool win_is_visible(int wid);
static bool ensure_web_visuals(View *v);
static void release_view_visuals(View *v);
static bool create_view_visuals(View *v);
static void sync_hover_for_window(int wid);
static View *view_at_in(int wid, double x, double y);
static void decode_snap(View *v, IStream *st);
static void outside(View *v, int state);
static void stood(View *v);
static void tell(View *v, int state);
static void win_player_snap(View *v);  // (win_player.h)

#include "win_web.h"
#include "win_player.h"

static void clear_hover_view(View *v) {
  if (!v || hovered != v->vid) return;
  hovered = 0;
  if (v->comp)
    v->comp->SendMouseInput(COREWEBVIEW2_MOUSE_EVENT_KIND_LEAVE, COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_NONE, 0, POINT{0, 0});
}

static void sync_hover_view(View *v) {
  if (!v || hovered != v->vid) return;
  HWND hw = (HWND)mb_app_hwnd_of(v->wid);
  POINT pt;
  double s = v->raster > 0 ? v->raster : mb_app_scale_for(v->wid);
  if (s <= 0) s = 1.0;
  if (!hw || !GetCursorPos(&pt)) {
    clear_hover_view(v);
    return;
  }
  HWND top = WindowFromPoint(pt);
  if (!top || (top != hw && !IsChild(hw, top)) || !ScreenToClient(hw, &pt) || view_at_in(v->wid, pt.x / s, (pt.y - mb_app_top_inset_px(v->wid)) / s) != v)
    clear_hover_view(v);
}

static void sync_hover_for_window(int wid) {
  if (hovered) sync_hover_view(find(hovered));
  // Coalesced in win_app.c (O(1) no-op when !canvas_hovered or already queued): avoids per-view
  // GetCursorPos/WindowFromPoint syscalls during scroll/animation while still reconciling stationary cursors.
  mb_app_sync_canvas_hover(wid);
}

// Its state for the app (host_native.pion's set_outside, kind 2): 1 ready (a page loaded), -1 failed, 0 waiting on the
// app now (a site's request): told between frames (mb_views_tell).
static void outside(View *v, int state) {
  told.push_back({v->vid, state});
  vlog("view %d: told %d", v->vid, state);
  mb_host_request_frame();
}

// How it stands (mb_host_view_info) may have changed: the app told where it did, between frames (mb_views_tell: kind 13,
// packages/ui/src/hostcall.pion's outside_stood), which reads it then, not each frame. Asked as anything changes (what its
// player's page says, its bytes, a page loaded): told only where something did.
static void stood(View *v) {
  if (v->closed) return;
  double now[10];
  int st = mb_host_view_info(v->vid, now);
  if (v->stood_told && st == v->stood_state && !memcmp(now, v->stood_said, sizeof now)) return;
  bool waiting = v->stood_told && std::find(stoods.begin(), stoods.end(), v->vid) != stoods.end();
  v->stood_told = true;
  v->stood_state = st;
  memcpy(v->stood_said, now, sizeof now);
  if (!waiting) stoods.push_back(v->vid);
  mb_host_request_frame();
}

static void tell(View *v, int state) {
  if (v->told && state > 0) return;
  v->told = state > 0;
  outside(v, state);
  stood(v);
}


static double scale_now(void) { return mb_app_scale(); }

// Its box put among the others' of its window as its z says: under the lowest of those over it, else over them all.
// (AddVisual with no reference visual and insertAbove TRUE puts it under all of them: FALSE, over them.)
static bool stack(View *v) {
  IDCompositionVisual *under = (IDCompositionVisual *)mb_render_views_visual_of(v->wid);
  bool reattaching = v->player && v->player->layer_waiting;
  if (v->player) {
    WinPlayer *p = v->player;
    // An opaque fallback may be permanent or waiting for a composed chain.
    p->layer_waiting = !under && mb_render_views_retrying(v->wid);
    if (!under) {
      p->presented = false;
      p->layer_failed = !p->layer_waiting && mb_render_device();
    } else if (!v->box && (reattaching || !p->layer_failed)) {
      p->layer_failed = false;
      win_player_create_layer(v);
    }
  }
  bool attached = false;
  if (under && v->box) {
    View *over = NULL;
    for (auto &kv : views) {
      View *o = kv.second;
      if (o != v && o->wid == v->wid && o->box && o->visual_stacked && o->z > v->z && (!over || o->z < over->z))
        over = o;
    }
    under->RemoveVisual(v->box.Get());
    HRESULT hr = under->AddVisual(v->box.Get(), FALSE, over ? over->box.Get() : NULL);
    attached = SUCCEEDED(hr);
    if (v->player) v->player->layer_failed = FAILED(hr);
  }
  v->visual_stacked = attached;
  if (reattaching && !v->player->layer_waiting) win_player_device_restored(v);
  if (v->player) win_player_tell_layer(v);
  return attached;
}

// Media is black before the first picture. Match WebView2's default background for pages (0xRRGGBBFF),
// including the browser's explicit opt-out of an opaque background.
static unsigned long view_bg_rgba(const View *v) {
  if (v->kind == 1 || v->kind == 4) return 0x000000FFul;
  unsigned long raw = (v->kind == 5 && v->opts.has_bg) ? v->opts.bg : 0xFFFFFFFFul;
  if ((raw & 255ul) == 0) return 0ul;
  return (raw & 0xFFFFFF00ul) | 0xFFul;
}

// Whether the backing changed and needs a commit. A missing context is retried at placement.
static bool sync_view_bg_visual(View *v) {
  if (!v || !v->bg_vis) return false;
  unsigned long eff = view_bg_rgba(v);
  if (eff == 0ul) {
    if (!v->bg_has_surf && !v->bg_surf) return false;
    v->bg_vis->SetContent(NULL);
    v->bg_surf.Reset();
    v->bg_has_surf = false;
    v->bg_drawn = 0;
    return true;
  }
  if (v->bg_has_surf && v->bg_drawn == eff) return false;
  IDCompositionDevice *dc = (IDCompositionDevice *)mb_render_dcomp();
  ID3D11DeviceContext *ctx = (ID3D11DeviceContext *)mb_render_context();
  if (!dc || !ctx) return false;
  if (!v->bg_surf &&
      FAILED(dc->CreateSurface(1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_ALPHA_MODE_PREMULTIPLIED, &v->bg_surf))) {
    v->bg_surf.Reset();
    return false;
  }
  // (its pixel where BeginDraw says: a surface may be a part of a larger one, at an offset in it)
  POINT off = {0, 0};
  ComPtr<ID3D11Texture2D> tex;
  HRESULT hr = v->bg_surf->BeginDraw(NULL, IID_PPV_ARGS(&tex), &off);
  if (SUCCEEDED(hr)) {
    D3D11_BOX box = {(UINT)off.x, (UINT)off.y, 0, (UINT)off.x + 1, (UINT)off.y + 1, 1};
    uint32_t r = (uint32_t)(eff >> 24 & 255ul), g = (uint32_t)(eff >> 16 & 255ul), b = (uint32_t)(eff >> 8 & 255ul);
    uint32_t bgra = (0xFFu << 24) | (r << 16) | (g << 8) | b;
    ctx->UpdateSubresource(tex.Get(), 0, &box, &bgra, 4, 4);
    tex.Reset();  // (the texture let go of before EndDraw)
    hr = v->bg_surf->EndDraw();
  }
  if (FAILED(hr)) {
    // (none shown rather than a pixel half drawn: tried again as it is next placed)
    bool had = v->bg_has_surf;
    v->bg_vis->SetContent(NULL);
    v->bg_surf.Reset();
    v->bg_has_surf = false;
    v->bg_drawn = 0;
    return had;
  }
  v->bg_vis->SetContent(v->bg_surf.Get());
  v->bg_has_surf = true;
  v->bg_drawn = eff;
  return true;
}

// A view's visuals let go of: its box off its window's, its backing and content with it.
static void release_view_visuals(View *v) {
  if (v->wid >= 0 && v->box) {
    IDCompositionVisual *under = (IDCompositionVisual *)mb_render_views_visual_of(v->wid);
    if (under) under->RemoveVisual(v->box.Get());
  }
  v->round.Reset();
  v->bg_scale.Reset();
  v->bg_surf.Reset();
  v->bg_vis.Reset();
  v->bg_holder.Reset();
  v->content.Reset();
  v->box.Reset();
  v->bg_has_surf = false;
  v->bg_drawn = 0;
  v->visual_stacked = false;
  v->visual_retry_under = NULL;
}

// Build the subtree hidden until placement. The caller stacks it: stack itself can recreate a player's layer.
static bool create_view_visuals(View *v) {
  IDCompositionDevice *dc = (IDCompositionDevice *)mb_render_dcomp();
  if (!dc || FAILED(dc->CreateVisual(&v->box)) || FAILED(dc->CreateVisual(&v->bg_holder)) ||
      FAILED(dc->CreateVisual(&v->bg_vis)) || FAILED(dc->CreateVisual(&v->content)) ||
      FAILED(v->bg_vis->SetBitmapInterpolationMode(DCOMPOSITION_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR)) ||
      FAILED(v->bg_holder->AddVisual(v->bg_vis.Get(), FALSE, NULL)) ||
      FAILED(v->box->AddVisual(v->bg_holder.Get(), FALSE, NULL)) ||
      FAILED(v->box->AddVisual(v->content.Get(), TRUE, v->bg_holder.Get())) ||
      FAILED(v->box->SetClip(D2D_RECT_F{0, 0, 0, 0}))) {
    release_view_visuals(v);
    return false;
  }
  sync_view_bg_visual(v);
  return true;
}

// Keep an existing web view's placement when its controller arrives.
static bool ensure_web_visuals(View *v) {
  if (v->wid < 0 || !mb_render_views_visual_of(v->wid) || !mb_render_dcomp()) return false;
  if (v->box && v->content) {
    sync_view_bg_visual(v);
    return true;
  }
  if (v->box || v->content) release_view_visuals(v);
  if (!create_view_visuals(v)) return false;
  stack(v);  // over the views opened (or raised) before it, under those raised since
  return true;
}

// How the views are stacked, the lowest first (VIEWSTACK: scripts/host_contract.sh HOST views compares it with the
// order the app told, VIEWSTACKTOLD).
static void say_stack(void) {
  std::vector<View *> order;
  for (auto &kv : views) order.push_back(kv.second);
  std::sort(order.begin(), order.end(), [](View *a, View *b) { return a->z < b->z; });
  std::string line = "VIEWSTACK";
  for (View *v : order) line += " " + std::to_string(v->vid);
  vlog_stdout("%s", line.c_str());
}

static bool web_ensure_visual_target(View *v) {
  if (!v || !v->comp || v->wid < 0) return false;
  if (!mb_render_views_visual_of(v->wid) || !mb_render_dcomp()) {
    v->visual_bind_due = true;
    v->visual_stacked = false;
    return false;
  }
  if (!v->box || !v->content) {
    if (!ensure_web_visuals(v)) {
      v->visual_bind_due = true;
      v->visual_stacked = false;
      return false;
    }
  }
  if (!v->visual_stacked && !stack(v)) {
    v->visual_bind_due = true;
    return false;
  }
  if (v->visual_bind_due) {
    if (FAILED(v->comp->put_RootVisualTarget(v->content.Get()))) return false;
    v->visual_bind_due = false;
  }
  v->visual_retry_under = NULL;
  return true;
}

// Taken to the window in place where it is in another (a window's frames placing it: the app's tree draws it there now):
// its box off that window's views and among this one's, its web view's window this one (its input, its scale).
static void moved_here(View *v) {
  int wid = mb_app_wid();
  if (v->wid == wid) return;
  IDCompositionVisual *was = (IDCompositionVisual *)mb_render_views_visual_of(v->wid);
  if (was && v->box) was->RemoveVisual(v->box.Get());
  v->visual_stacked = false;
  v->visual_retry_under = NULL;
  if (captured == v->vid) {
    captured = 0;
    ReleaseCapture();
  }
  clear_hover_view(v);
  vlog("view %d: to window %d from %d", v->vid, wid, v->wid);
  v->wid = wid;
  if (web_needs_visual_bind(v)) {
    web_ensure_visual_target(v);
  } else {
    stack(v);
  }
  if (v->ctl && !v->hidden_parent_hwnd) web_reparent_or_defer(v, (HWND)mb_app_hwnd_now());
}

static bool win_is_visible(int wid) {
  if (wid < 0) return false;
  auto it = win_hidden.find(wid);
  return it == win_hidden.end() || !it->second;
}

// Whether WebView2 should keep its controller visible: a view on screen in a visible window, or in one about to be
// (mb_views_prepare), or one whose frame or snapshot is being captured.
static bool should_be_visible(const View *v) {
  if (v->wid < 0) return false;
  bool on_screen = v->shown && v->placed && (win_is_visible(v->wid) || win_preparing.count(v->wid));
  if (v->snapping || v->still_state == 1) return true;
  return on_screen;
}

// A web view's move out of its hidden parent that could not be done (its window told shown before Windows has it so, or
// the move refused): tried again a second long, then as its window or its place is next told.
#define HANDOFF_RETRY_MS 50
#define HANDOFF_TRIES 20
static UINT_PTR handoff_timer;
static void handoff_stop_if_idle() {
  if (!handoff_timer) return;
  for (auto &kv : views)
    if (kv.second->handoff_due) return;
  KillTimer(NULL, handoff_timer);
  handoff_timer = 0;
}
static VOID CALLBACK handoff_timer_proc(HWND, UINT, UINT_PTR, DWORD) {
  std::vector<int> due;
  for (auto &kv : views)
    if (kv.second->handoff_due) due.push_back(kv.first);
  for (int vid : due) {
    View *v = find(vid);
    if (!v) continue;
    v->handoff_due = false;
    if (++v->handoff_tries >= HANDOFF_TRIES) continue;
    if (v->wid >= 0 && web_needs_visual_bind(v)) {
      if (v->placed) {
        apply_place(v);
        if (v->wid != mb_app_wid()) {
          sync_hover_for_window(v->wid);
          mb_render_commit();
        }
      } else {
        web_ensure_visual_target(v);
        apply_visibility(v);
        mb_render_commit();
      }
    } else {
      apply_visibility(v);
    }
  }
  handoff_stop_if_idle();
}
static void handoff_later(View *v) {
  if (v->handoff_tries >= HANDOFF_TRIES) return;
  v->handoff_due = true;
  if (!handoff_timer) handoff_timer = SetTimer(NULL, 0, HANDOFF_RETRY_MS, handoff_timer_proc);
}

// Synchronize WebView2 controller visibility and renderer suspension (or native player visibility) with current state.
static void apply_visibility(View *v) {
  if (!v || v->closed) return;
  if (v->kind == 1) {
    win_player_set_visible(v, v->wid >= 0 && v->shown && v->placed && win_is_visible(v->wid));
    return;
  }
  if (!v->ctl) return;
  bool on_screen = !put_away(v) && win_is_visible(v->wid);
  bool vis = should_be_visible(v);
  bool keep_hidden_handoff = false;
  if (web_needs_parent_handoff(v) && !web_holds_hidden_until_visible(v) && v->wid >= 0) {
    HWND target = (HWND)mb_app_hwnd_of(v->wid);
    if (web_parent_hwnd_ok(target) && SUCCEEDED(v->ctl->put_ParentWindow(target))) {
      v->parent_sync_due = false;
      destroy_hidden_parent(v);
      handoff_stop_if_idle();
    } else if (!vis && web_parent_hwnd_ok(target)) {
      handoff_later(v);
      keep_hidden_handoff = v->handoff_due;
    }
  }
  if (vis) {
    if (web_needs_parent_handoff(v) && on_screen) {
      HWND target = (HWND)mb_app_hwnd_of(v->wid);
      bool target_ready = web_parent_hwnd_ok(target) &&
                          (!web_holds_hidden_until_visible(v) || IsWindowVisible(target));
      if (!target_ready || FAILED(v->ctl->put_ParentWindow(target))) {
        // (kept in its hidden parent, unseen and without the focus, till a later try)
        handoff_later(v);
        clear_hover_view(v);
        if (captured == v->vid) {
          captured = 0;
          captured_buttons = 0;
          ReleaseCapture();
        }
        // (its window made ready: its page kept drawing there, it is in the window's visuals all the same)
        if (v->is_visible && !win_preparing.count(v->wid)) {
          v->ctl->put_IsVisible(FALSE);
          v->is_visible = false;
        }
        sync_view_audio(v);
        return;
      }
      v->parent_sync_due = false;
      destroy_hidden_parent(v);
      handoff_stop_if_idle();
    }
    if (web_needs_visual_bind(v)) {
      handoff_later(v);
      clear_hover_view(v);
      if (captured == v->vid) {
        captured = 0;
        captured_buttons = 0;
        ReleaseCapture();
      }
      if (v->is_visible) {
        v->ctl->put_IsVisible(FALSE);
        v->is_visible = false;
      }
      sync_view_audio(v);
      return;
    }
    if (v->handoff_due || v->handoff_tries) {
      v->handoff_due = false;
      v->handoff_tries = 0;
      handoff_stop_if_idle();
    }
    resume_view(v);
    if (!on_screen) clear_hover_view(v);
    sync_view_audio(v);
    if (!v->is_visible) {
      v->ctl->put_IsVisible(TRUE);
      v->is_visible = true;
    }
    if (on_screen) {
      browser_try_apply_pending_focus(v);
      // (its window in use again before it was seen)
      if (v->focus_back && GetFocus() == (HWND)mb_app_hwnd_of(v->wid)) browser_take_focus(v);
    }
    return;
  }
  if (v->placed && v->pending_focus) v->pending_focus = false;
  if (!v->shown) v->focus_back = false;
  if (!keep_hidden_handoff) {
    v->handoff_due = false;
    v->handoff_tries = 0;
    handoff_stop_if_idle();
  }
  clear_hover_view(v);
  if (captured == v->vid) {
    captured = 0;
    ReleaseCapture();
  }
  // (suspended while put away, and no longer, its window still out of sight: it plays on)
  if (v->suspended && !page_held(v)) resume_view(v);
  sync_view_audio(v);
  // A page waiting on kDrawn will draw no rAF frames while hidden: tell ready now so it does not stall.
  if (v->kind == 2 && v->loaded && !v->told) tell(v, 1);
  if (v->is_visible) {
    v->ctl->put_IsVisible(FALSE);
    v->is_visible = false;
  }
  if (!v->snap.empty()) {
    v->snap.clear();
    v->snap.shrink_to_fit();
    v->snap_w = v->snap_h = 0;
  }
  maybe_suspend(v);
}

// Placed as it was last told: its box at the clip, the web view (and its backing) at its rect within it, hidden by an
// empty clip. A web view's backing placed before its web view is made, committed with the frame that cuts its hole.
static void apply_place(View *v) {
  if (v->wid < 0) return;
  if (web_needs_visual_bind(v)) web_ensure_visual_target(v);
  // A device rebuild or async WebView2 creation can place a view belonging to
  // another window while another window is current: resolve that window's own
  // scale instead of skipping non-media views.
  bool here = v->wid == mb_app_wid();
  double s = here ? scale_now() : mb_app_scale_for(v->wid);
  if (!(s > 0)) s = v->raster;
  if (!(s > 0)) return;
  bool media = v->kind == 1 || v->kind == 4;
  if (media) {
    v->raster = s;
    if (!v->box) return apply_visibility(v);
  }
  if (!v->box || (!v->ctl && !v->bg_holder && v->kind != 4 && v->kind != 1)) {
    if (v->ctl) apply_visibility(v);
    return;
  }
  ComPtr<ICoreWebView2Controller3> c3;
  if (v->ctl && v->raster != s && SUCCEEDED(v->ctl.As(&c3))) c3->put_RasterizationScale(s), v->raster = s;
  double bx = round(v->cx0 * s), by = round(v->cy0 * s);
  v->box->SetOffsetX((float)bx);
  v->box->SetOffsetY((float)by);
  D2D_RECT_F clip = {0, 0, 0, 0};
  if (v->shown) clip = {0, 0, (float)fmax(0, round(v->cx1 * s) - bx), (float)fmax(0, round(v->cy1 * s) - by)};
  v->box->SetClip(clip);
  // its content's edges each on the device pixel nearest it (right minus left, not its width rounded: that can land a
  // pixel off the hole's edge)
  double px0 = round(v->x * s), py0 = round(v->y * s);
  double pw = fmax(0, round((v->x + fmax(0, v->w)) * s) - px0), ph = fmax(0, round((v->y + fmax(0, v->h)) * s) - py0);
  v->content->SetOffsetX((float)(px0 - bx));
  v->content->SetOffsetY((float)(py0 - by));
  RECT r = {0, 0, (LONG)pw, (LONG)ph};
  if (v->ctl) v->ctl->put_Bounds(r);
  // its backing at the same rect: its pixel (drawn again where the device had no context as it opened) stretched to it
  // (the clip on the holder, the scale on the pixel's visual under it: a clip is cut in its own visual's space)
  if (v->bg_holder && v->bg_vis) {
    sync_view_bg_visual(v);
    v->bg_holder->SetOffsetX((float)(px0 - bx));
    v->bg_holder->SetOffsetY((float)(py0 - by));
    IDCompositionDevice *dc = (IDCompositionDevice *)mb_render_dcomp();
    if (!v->bg_scale && dc && SUCCEEDED(dc->CreateScaleTransform(&v->bg_scale)) && v->bg_scale)
      v->bg_vis->SetTransform(v->bg_scale.Get());
    if (v->bg_scale) {
      v->bg_scale->SetCenterX(0.0f);
      v->bg_scale->SetCenterY(0.0f);
      v->bg_scale->SetScaleX((float)pw);
      v->bg_scale->SetScaleY((float)ph);
    }
  }
  // its corners round (as the hole the app paints for it): its content's visual cut to its rect, rounded
  if (v->r[0] != 0 || v->r[1] != 0 || v->r[2] != 0 || v->r[3] != 0) {
    IDCompositionDevice *dc = (IDCompositionDevice *)mb_render_dcomp();
    if (!v->round && dc) dc->CreateRectangleClip(&v->round);
    if (v->round) {
      float r0 = (float)(fabs(v->r[0]) * s), r1 = (float)(fabs(v->r[1]) * s);
      float r2 = (float)(fabs(v->r[2]) * s), r3 = (float)(fabs(v->r[3]) * s);
      v->round->SetLeft(0.0f);
      v->round->SetTop(0.0f);
      v->round->SetRight((float)pw);
      v->round->SetBottom((float)ph);
      v->round->SetTopLeftRadiusX(r0);
      v->round->SetTopLeftRadiusY(r0);
      v->round->SetTopRightRadiusX(r1);
      v->round->SetTopRightRadiusY(r1);
      v->round->SetBottomRightRadiusX(r2);
      v->round->SetBottomRightRadiusY(r2);
      v->round->SetBottomLeftRadiusX(r3);
      v->round->SetBottomLeftRadiusY(r3);
      v->content->SetClip(v->round.Get());
      if (v->bg_holder) v->bg_holder->SetClip(v->round.Get());
    }
  } else if (v->round) {
    v->content->SetClip((IDCompositionClip *)NULL);
    if (v->bg_holder) v->bg_holder->SetClip((IDCompositionClip *)NULL);
    v->round.Reset();
  }
  apply_visibility(v);
  // Device restoration commits all windows together. Only the current window needs hover and frame work.
  if (here) {
    sync_hover_for_window(v->wid);
    mb_render_commit_with_frame();
  }
  // (a stream's or native player's picture stretched to its rect: committed with the frame too)
  if (v->kind == 4) mb_stream_placed(v->sid, pw, ph, s);
  else if (v->kind == 1) win_player_placed(v, pw, ph);
  // where it is now, in device pixels (scripts/host_contract.sh HOST views compares it with VIEWTOLD)
  if (v->shown) {
    double k0 = v->round ? fabs(v->r[0]) * s : 0.0, k1 = v->round ? fabs(v->r[1]) * s : 0.0;
    double k2 = v->round ? fabs(v->r[2]) * s : 0.0, k3 = v->round ? fabs(v->r[3]) * s : 0.0;
    vlog_stdout("VIEWAT %d %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f", v->vid, px0, py0, pw, ph, bx, by,
                bx + clip.right, by + clip.bottom, fmax(fmax(k0, k1), fmax(k2, k3)), k0, k1, k2, k3);
  }
}

// ---- its picture for snapshots ----

static void decode_snap(View *v, IStream *st) {
  LARGE_INTEGER zero = {};
  st->Seek(zero, STREAM_SEEK_SET, NULL);
  ComPtr<IWICImagingFactory> wic;
  ComPtr<IWICBitmapDecoder> dec;
  ComPtr<IWICBitmapFrameDecode> frame;
  ComPtr<IWICBitmapSource> conv;
  UINT w = 0, h = 0;
  if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) ||
      FAILED(wic->CreateDecoderFromStream(st, NULL, WICDecodeMetadataCacheOnDemand, &dec)) ||
      FAILED(dec->GetFrame(0, &frame)) ||
      FAILED(WICConvertBitmapSource(GUID_WICPixelFormat32bppPBGRA, frame.Get(), &conv)) ||
      FAILED(conv->GetSize(&w, &h)) || !w || !h) {
    vlog("view %d: its picture could not be read", v->vid);
    return;
  }
  std::vector<uint8_t> px((size_t)w * h * 4);
  if (FAILED(conv->CopyPixels(NULL, w * 4, (UINT)px.size(), px.data()))) return;
  v->snap.swap(px);
  v->snap_w = (int)w;
  v->snap_h = (int)h;
}

// ---------------------------------------------------------------------------
// The host API the app calls

// A stream's picture (kind 4): its box and the visual its layer goes in, ready at once (told as the app has its ticket:
// at the next frame).
static View *open_stream_view(int sid) {
  IDCompositionDevice *dc = (IDCompositionDevice *)mb_render_dcomp();
  if (!dc || sid <= 0 || !mb_stream_layers_here()) return NULL;
  View *v = new (std::nothrow) View;
  if (!v) return NULL;
  v->kind = 4;
  v->wid = mb_app_wid();
  if (!create_view_visuals(v)) {
    delete v;
    return NULL;
  }
  v->sid = sid;
  v->touch = "through";  // a picture takes no input: the app's over it
  v->loaded = true;
  v->loading = false;
  return v;
}

extern "C" int32_t mb_host_view_open(int32_t kind, moonbit_string_t arg) {
  if (kind == 4) {
    std::wstring a = wstr(arg);
    View *v = open_stream_view(_wtoi(a.c_str()));
    if (!v) return 0;
    v->vid = ++next_vid;
    v->z = ++next_z;
    views[v->vid] = v;
    stack(v);
    mb_stream_attach(v->sid, v->content.Get());
    vlog("view %d: open stream %d's layer", v->vid, v->sid);
    tell(v, 1);
    return v->vid;
  }
  if (kind == 1) {
    // (memory out: no view, 0, never std::bad_alloc thrown across the C boundary: std::terminate)
    View *v = new (std::nothrow) View;
    if (!v) return 0;
    v->vid = ++next_vid;
    v->kind = 1;
    v->wid = mb_app_wid();
    v->z = ++next_z;
    if (!win_player_init(v, wstr(arg))) {
      delete v;
      return 0;
    }
    views[v->vid] = v;
    stack(v);
    vlog("view %d: open native player (%s)", v->vid, utf8(v->mime.c_str()).c_str());
    v->player->cache->start_probe();
    return v->vid;
  }
  if (kind != 2 && kind != 3 && kind != 5 && kind != 7) return 0;
  // (a page with settings: a line of them, read whole or refused (browser_settings.h's mb_page_settings_opts), then its
  // HTML; a page from here on. `media_needs_tap` asks for what WebView2 does unasked: its autoplay policy is its whole
  // environment's, and the default one lets nothing sound before a person's tap in the page)
  std::wstring page = kind == 2 || kind == 7 ? wstr(arg) : std::wstring();
  if (kind == 7) {
    size_t end = page.find(L'\n');
    std::string json = end == std::wstring::npos ? std::string() : utf8(page.c_str(), (int)end);
    int needs_tap = 0;
    if (json.find('\0') != std::string::npos || !mb_page_settings_opts(json.c_str(), &needs_tap)) {
      vlog("view: page refused its settings");
      return 0;
    }
    page.erase(0, end + 1);
    kind = 2;
  }
  // (a site's start, and its settings past a line break: ui's NativeView::site, `media_ask` / `bridged`, read whole or
  // refused: browser_settings.h's mb_site_settings_opts)
  std::wstring site_start = kind == 3 ? wstr(arg) : std::wstring();
  int site_media_ask = 0;
  int site_bridged = 1;
  size_t snl = site_start.find(L'\n');
  if (snl != std::wstring::npos) {
    std::string json = utf8(site_start.c_str() + snl + 1, (int)(site_start.size() - snl - 1));
    site_start.resize(snl);
    if (json.find('\0') != std::string::npos || site_start.find(L'\r') != std::wstring::npos ||
        site_start.find(L'\0') != std::wstring::npos ||
        !mb_site_settings_opts(json.c_str(), &site_media_ask, &site_bridged)) {
      vlog("view: site refused its settings");
      return 0;
    }
  }
  // (a browser's address, and its settings past a line break: ui's browser_settings, `partition` and `leave_zones`)
  std::wstring first = kind == 5 ? wstr(arg) : std::wstring();
  std::string partition, preload, iso_preload;
  std::vector<std::string> zones;
  mb_browser_opts bopts = {};
  size_t nl = first.find(L'\n');
  if (nl != std::wstring::npos) {
    std::string json = utf8(first.c_str() + nl + 1, (int)(first.size() - nl - 1));
    first.resize(nl);
    char *part = NULL, **zs = NULL, *pre = NULL, *iso = NULL;
    size_t nz = 0, pre_len = 0;
    // (read whole or refused: browser_settings.h; a NUL in it, which would end the C string short, refused too)
    if (json.find('\0') != std::string::npos ||
        !mb_browser_settings_ex(json.c_str(), &part, &zs, &nz, &bopts, &pre, &pre_len, &iso)) {
      vlog("view: browser refused its settings");
      return 0;
    }
    partition = part;
    for (size_t i = 0; i < nz; i++) zones.push_back(zs[i]);
    mb_browser_settings_free(part, zs, nz);
    if (pre) preload.assign(pre, pre_len);
    free(pre);
    if (iso) iso_preload = iso;
    free(iso);
  }
  if (kind == 5 && !browser_addr_ok(first)) {
    vlog("view: browser refused its first address");
    return 0;
  }
  // (before the run's first frame is begun (the app's first tree, its window not made yet), taken now and made once that
  // frame is done: mb_views_after_first_frame; what it says of itself said then too, not here, where each line said to
  // the console is waited for (4 ms each, measured where it is a file) while the first frame waits; the runtime looked
  // for then too: finding it takes a tenth of a second the first time, measured, which the first frame does not wait
  // for; none then, the view fails, as one that could not be made)
  bool later = !mb_app_first_frame_begun();
  if (!later && !mb_render_dcomp()) return 0;
  if (!later && !runtime_here()) return 0;
  View *v = new (std::nothrow) View;
  if (!v) return 0;
  v->vid = ++next_vid;
  v->kind = kind;
  v->wid = mb_app_wid();
  v->z = ++next_z;
  if (kind == 2) {
    v->html = utf8(page.c_str(), (int)page.size());
    v->html_len = (int)v->html.size();
    if (!later) vlog("view %d: open web page (%d bytes)", v->vid, v->html_len);
  } else if (kind == 5) {
    v->start = first;
    v->partition = partition;
    v->zones = zones;
    v->opts = bopts;
    v->user_muted = (bopts.muted != 0);
    v->preload = preload;
    v->iso_preload = std::move(iso_preload);
    // (a partition being deleted from the device: the run's InPrivate profile of it, never the folder being deleted)
    if (v->opts.persistent && kept_being_deleted(partition)) {
      v->opts.persistent = 0;
      vlog("view %d: browser kept for the run alone (its partition being deleted)", v->vid);
    }
    // (its profile and its partition's generation taken now: one dropped before its web view is made is not its)
    v->gen = browser_gen_of(partition);
    v->profile = browser_profile(v->gen);
    if (!later) vlog("view %d: open browser", v->vid);
  } else {
    v->start = site_start;
    v->opts.media_ask = site_media_ask;
    v->unbridged = !site_bridged;
    if (v->start.empty()) v->start = L"/";
    if (!later) vlog("view %d: open site at a path of %lu", v->vid, (unsigned long)v->start.size());
  }
  views[v->vid] = v;
  if (later) {
    v->make_after_frame = true;
    return v->vid;
  }
  // (its box and backing there at once: the hole the app paints for it shows the page's background colour from its
  // first frame, not the window's backdrop, while its web view is made and before its page draws)
  int vid = v->vid;
  if (!view_uses_default_env(v)) {
    ensure_web_visuals(v);
    make_web(v);
  } else {
    if (env_state >= 0) ensure_web_visuals(v);
    if (env_state == 2) make_web(v);
    else if (env_state == 0) make_env();
    else if (env_state < 0) fail(v, "no WebView2 environment", E_FAIL);
  }
  return vid;
}

extern "C" void mb_host_view_place(int32_t vid, double x, double y, double w, double h, double cx0, double cy0,
                                   double cx1, double cy1, double r0, double r1, double r2, double r3,
                                   int32_t shown) {
  View *v = find(vid);
  if (!v) return;
  bool s = shown != 0;
  if (!web_needs_visual_bind(v) && !v->parent_sync_due && v->placed && v->shown == s && v->wid == mb_app_wid() &&
      v->x == x && v->y == y && v->w == w && v->h == h && v->cx0 == cx0 && v->cy0 == cy0 && v->cx1 == cx1 &&
      v->cy1 == cy1 && v->r[0] == r0 && v->r[1] == r1 && v->r[2] == r2 && v->r[3] == r3)
    return;
  bool reset_retry = v->wid != mb_app_wid() || v->shown != s;
  v->placed = true;
  v->shown = s;
  v->x = x; v->y = y; v->w = w; v->h = h;
  v->cx0 = cx0; v->cy0 = cy0; v->cx1 = cx1; v->cy1 = cy1;
  v->r[0] = r0; v->r[1] = r1; v->r[2] = r2; v->r[3] = r3;
  if (reset_retry) v->handoff_tries = 0;
  moved_here(v);
  apply_place(v);
}

extern "C" void mb_host_view_close(int32_t vid) {
  View *v = find(vid);
  if (!v) return;
  // (first what waits on it, or on its page: win_web.h's popups)
  popup_settle(v, false);
  popups_drop(vid);
  views.erase(vid);
  if (v->handoff_due) {
    v->handoff_due = false;
    handoff_stop_if_idle();
  }
  v->closed = true;
  while (!v->downloads.empty()) download_end(v, v->downloads.begin()->first, false, true);
  v->grab_gen++;
  for (auto &kv : v->reqs) {
    if (kv.second->deferral) kv.second->deferral->Complete();
    delete kv.second;
  }
  v->reqs.clear();
  if (v->kind == 1) win_player_close(v);
  clear_hover_view(v);
  if (v->web) {
    ComPtr<ICoreWebView2_8> w8;
    if (SUCCEEDED(v->web.As(&w8))) w8->put_IsMuted(TRUE);
    if (!v->suspended) eval_page_audio(v, L"close");
  }
  // (its downloads no longer watched: its web view's handler let go of before it is)
  if (v->dl_watched && v->web) {
    ComPtr<ICoreWebView2_4> w4;
    if (SUCCEEDED(v->web.As(&w4))) w4->remove_DownloadStarting(v->dl_tok);
    v->dl_watched = false;
  }
  if (v->dialog_watched && v->web) {
    v->web->remove_ScriptDialogOpening(v->dialog_tok);
    v->dialog_watched = false;
  }
  dismiss_dialogs(v, false);
  if (v->perm_watched && v->web) {
    v->web->remove_PermissionRequested(v->perm_tok);
    v->perm_watched = false;
  }
  unwatch_frames(v);
  if (v->fav_watched && v->web) {
    ComPtr<ICoreWebView2_15> w15;
    if (SUCCEEDED(v->web.As(&w15)) && w15) w15->remove_FaviconChanged(v->fav_tok);
    v->fav_watched = false;
  }
  v->pending_focus = false;
  if (v->src_watched && v->web) {
    v->web->remove_SourceChanged(v->src_tok);
    v->src_watched = false;
  }
  if (v->fs_watched && v->web) {
    v->web->remove_ContainsFullScreenElementChanged(v->fs_tok);
    v->fs_watched = false;
  }
  if (v->got_focus_watched && v->ctl) {
    v->ctl->remove_GotFocus(v->got_focus_tok);
    v->got_focus_watched = false;
  }
  if (v->lost_focus_watched && v->ctl) {
    v->ctl->remove_LostFocus(v->lost_focus_tok);
    v->lost_focus_watched = false;
  }
  if (v->audio_watched && v->web) {
    ComPtr<ICoreWebView2_8> w8_audio;
    if (SUCCEEDED(v->web.As(&w8_audio)) && w8_audio) w8_audio->remove_IsDocumentPlayingAudioChanged(v->audio_playing_tok);
    v->audio_watched = false;
  }
  v->audio_playing = false;
  if (v->web) v->muted = true;
  v->iso_receivers.clear();
  v->iso_scripts.clear();
  forget_isolated(v);
  deny_pending_media(v, false);
  if (v->ctl) v->ctl->Close();
  destroy_hidden_parent(v);
  // (a stream's layer taken off it first)
  if (v->kind == 4) mb_stream_attach(v->sid, NULL);
  release_view_visuals(v);
  mb_render_commit();
  if (captured == vid) {
    captured = 0;
    ReleaseCapture();
  }
  if (hovered == vid) hovered = 0;
  if (v->kind == 1 && v->buffering && v->buf_since) {
    ULONGLONG dt = GetTickCount64() - v->buf_since;
    vlog("view %d: closed while buffering for %llu ms (pos=%.0f ms, ahead=%.0f ms, given=%.0f/%.0f, drawn=%d)", vid,
         (unsigned long long)dt, v->pos, v->ahead, v->given, v->total, v->drawn);
  }
  vlog("view %d: closed", vid);
  // (the last browser of a partition kept on the device dropped while it was open: its store deleted, as its browser
  // process lets go of its folder)
  if (v->kind == 5 && v->opts.persistent && kept_deleting.count(kept_hex(v->partition)) && !kept_open(v->partition))
    kept_delete(v->partition);
  delete v;
}

extern "C" void mb_host_view_control(int32_t vid, int32_t op, double value) {
  View *v = find(vid);
  if (v && v->kind == 1) {
    win_player_control(v, op, value);
    return;
  }
  if (is_web(v) && op == 21) {
    grab_page(v);
    return;
  }
  if (is_web(v) && op == 23) {
    if (v->still_state == 1) {
      v->grab_gen++;
      v->still_state = 0;
      apply_visibility(v);
    }
    return;
  }
  if (!is_web(v)) return;
  if (op == 8) {
    // laid out at its rect over the scale, drawn at the scale
    if (value > 0) {
      v->zoom = value;
      if (v->ctl) v->ctl->put_ZoomFactor(value);
    }
    return;
  }
  if (op == 41) {
    if (v->closed) return;
    v->user_muted = (value != 0.0);
    apply_visibility(v);
    return;
  }
  if (op == 42) {
    // Dynamic browser bottom scroll inset is mobile-only (iOS/Android); no-op on Windows.
    return;
  }
  if (v->kind == 5 && op == 40) {
    if (v->closed) return;
    // (the app's own focus moved to something it draws: a request still queued is let go of)
    if (value != 0.0) {
      v->pending_focus = v->focus_back = false;
      return;
    }
    browser_focus_elsewhere(v);
    if (v->placed && !browser_is_visible_now(v)) {
      v->pending_focus = false;
      return;
    }
    if (!v->ctl || !v->placed || web_not_ready_for_screen(v)) {
      v->pending_focus = true;  // (done as it is made, first placed, or bound into its window)
    } else if (browser_is_visible_now(v)) {
      browser_take_focus(v);
    }
    return;
  }
  if ((v->kind != 3 && v->kind != 5) || !v->web) return;
  BOOL can = FALSE;
  switch (op) {
    case 5:
      resume_view(v);
      if (SUCCEEDED(v->web->get_CanGoBack(&can)) && can) v->web->GoBack(), iso_asks(v);
      break;
    case 6:
      resume_view(v);
      if (SUCCEEDED(v->web->get_CanGoForward(&can)) && can) v->web->GoForward(), iso_asks(v);
      break;
    case 7:
      resume_view(v);
      // (past the cache: only its DevTools protocol has it; a browser that refuses it reloads all the same)
      if (value == 0.0 ||
          FAILED(v->web->CallDevToolsProtocolMethod(L"Page.reload", L"{\"ignoreCache\":true}",
                                                    Callback<ICoreWebView2CallDevToolsProtocolMethodCompletedHandler>(
                                                        [vid](HRESULT r, LPCWSTR) -> HRESULT {
                                                          View *v = find(vid);
                                                          if (FAILED(r) && v && !v->closed && v->web)
                                                            v->web->Reload(), iso_asks(v);
                                                          return S_OK;
                                                        })
                                                        .Get())))
        v->web->Reload();
      iso_asks(v);
      break;
    case 12: v->web->Stop(); break;  // (its load stopped: what came of it stays)
  }
}

extern "C" int32_t mb_host_view_info(int32_t vid, double *out) {
  for (int i = 0; i < 10; i++) out[i] = 0;
  out[0] = -1;
  View *v = find(vid);
  if (!v) return -1;
  if (v->kind == 1) {
    // Playback state maintained by win_player.h (IMFMediaEngine events + playback timer).
    out[0] = v->dur;
    out[1] = v->pos;
    out[2] = v->playing;
    out[3] = v->vw;
    out[4] = v->vh;
    out[5] = v->given;
    out[6] = v->drawn;
    out[7] = v->buffering;
    out[8] = v->ahead;
    out[9] = v->ended;
    return win_player_state(v);
  }
  if (v->kind == 2) out[5] = v->html_len;
  out[6] = v->loaded ? 1 : 0;
  // (a browser's page that failed is said by its state's error, the view still there for the next)
  if (v->kind == 5 && !v->failed) return v->loaded || !v->error.empty() ? 1 : 0;
  return v->failed ? -1 : v->loaded ? 1 : 0;
}

// A player's next range to be read of its file, handed to the app once (its id, its offset and how many bytes).
extern "C" int32_t mb_host_view_read_next(int32_t vid, double *out) {
  View *v = find(vid);
  return (v && v->kind == 1) ? win_player_read_next(v, out) : 0;
}

// The app's bytes for a range, as they come; stored in the native player's shared cache.
extern "C" void mb_host_view_read_answer(int32_t vid, int32_t req, moonbit_bytes_t data, double total, int32_t more) {
  View *v = find(vid);
  if (!v || v->kind != 1) return;
  win_player_read_answer(v, req, (const uint8_t *)data, Moonbit_array_length(data), total, more);
}
// a player's frames' times (what 1), a page's grab: how it stands (what 2), the PNG
extern "C" moonbit_string_t mb_host_view_text(int32_t vid, int32_t what) {
  View *v = find(vid);
  if (v && what == 1 && v->kind == 1) return mstr(v->frames);
  if (!v || what != 2) return moonbit_make_string_raw(0);
  return mstr(std::to_wstring(v->still_state));
}
extern "C" int32_t mb_host_view_text_known(int32_t vid, int32_t what) {
  View *v = find(vid);
  if (!v) return 0;
  return what == 2 || (what == 1 && v->kind == 1 && v->frames_said) ? 1 : 0;
}
extern "C" moonbit_bytes_t mb_host_view_still(int32_t vid) {
  View *v = find(vid);
  size_t n = v ? v->still.size() : 0;
  moonbit_bytes_t out = moonbit_make_bytes((int32_t)n, 0);
  if (n) memcpy(out, v->still.data(), n);
  if (v) {
    v->still.clear();
    if (v->still_state == 2) v->still_state = 0;
  }
  return out;
}

// A camera's frame of brightness (@hostapi.view_luma): this host opens no camera view, so there is never one.
extern "C" moonbit_bytes_t mb_host_view_luma(int32_t vid, int32_t *out_dims) {
  (void)vid;
  if (out_dims) out_dims[0] = out_dims[1] = 0;
  return moonbit_make_bytes(0, 0);
}

extern "C" void mb_post(const char *channel, const char *json, size_t len, const uint8_t *bytes, size_t blen);

// What the app tells a view beyond its controls (host_native.pion view_tell): a script for its page, who takes the
// mouse on it ("through": the canvas, "vertical": the canvas its wheel's upright scroll), a site's settings (WebView2
// waits on a request's deferral as long as the app takes: no head wait here).
extern "C" void mb_host_view_tell(int32_t vid, int32_t what, moonbit_string_t text) {
  if (what == 17) {
    // One-shot browser viewport snapshots are unsupported on Windows (browser_caps bit 512 unset).
    // If called directly, reply ok:false so callers never dangle.
    std::wstring raw = wstr(text);
    long long req_id = 0;
    size_t idx = 0;
    while (idx < raw.size() && raw[idx] >= L'0' && raw[idx] <= L'9' && req_id <= 2147483647ll) {
      req_id = req_id * 10 + (raw[idx++] - L'0');
    }
    if (req_id >= 1 && req_id <= 2147483647ll && idx < raw.size() && raw[idx] == L':') {
      char buf[96];
      int n = snprintf(buf, sizeof buf, "{\"browser_snapshot\":{\"id\":%d,\"ok\":false}}", (int)req_id);
      if (n > 0 && (size_t)n < sizeof buf) mb_post("system", buf, (size_t)n, NULL, 0);
    }
    return;
  }
  View *v = find(vid);
  if (v && what == 5) {
    // raised over all the others (the app paints it after them)
    v->z = ++next_z;
    stack(v);
    sync_hover_for_window(v->wid);
    mb_render_commit();
    say_stack();
    return;
  }
  if (!v || v->kind < 2) return;
  // (a browser's page runs nothing of the app's unless it asked for a bridge)
  if (what == 1 && ((v->kind == 5 && !v->opts.bridge && !v->opts.preload) || v->unbridged)) {
    vlog("view %d: browser refused a script", vid);
    return;
  }
  std::wstring t = wstr(text);
  // a browser's background (0xRRGGBBAA in digits)
  if (what == 8) {
    // (digits alone, at most ten, within 0xFFFFFFFF: no sign, space, point or exponent, as every host reads it)
    bool digits = !t.empty() && t.size() <= 10 && t.find_first_not_of(L"0123456789") == std::wstring::npos;
    unsigned long long c = digits ? wcstoull(t.c_str(), NULL, 10) : 0;
    if (v->kind == 5 && digits && c <= 0xFFFFFFFFull) {
      v->opts.has_bg = 1, v->opts.bg = (unsigned long)c;
      set_web_background(v, (unsigned long)c);
      // (its backing too, its web view made or not)
      if (sync_view_bg_visual(v)) mb_render_commit();
    }
    return;
  }
  // the preload script of the popup being asked of, its own ("" none) instead of this browser's (popup_asked)
  if (what == 14) {
    if (v->kind == 5) v->popup_preload_own = true, v->popup_preload = utf8(t.c_str());
    return;
  }
  if (what == 15) {
    if (wants_isolated(v) && !v->closed && !v->failed) {
      v->iso_scripts.push_back(std::move(t));
      run_scripts(v);
    }
    return;
  }
  if (what == 16) {
    if (v->kind == 5) v->popup_isolated = utf8(t.c_str(), (int)t.size());
    return;
  }
  if (what == 12) {
    int ask, accept;
    char *value;
    if (v->kind == 5 && !v->closed && mb_browser_dialog_answer_parse(utf8(t.c_str()).c_str(), &ask, &accept, &value)) {
      auto it = v->dialogs.find(ask);
      if (it != v->dialogs.end()) {
        View::Dialog dialog = it->second;
        v->dialogs.erase(it);
        if (accept && (!dialog.prompt || SUCCEEDED(dialog.args->put_ResultText(uri_wide(value).c_str()))))
          dialog.args->Accept();
        dialog.deferral->Complete();
      }
      free(value);
    }
    return;
  }
  if (what == 11) {
    download_answer(v, utf8(t.c_str()));
    return;
  }
  // a browser's or a site's media capture permission answer ("<ask>:1" grant, "<ask>:0" deny)
  if (what == 10) {
    std::string s = utf8(t.c_str());
    int ask = 0, grant = 0;
    if ((v->kind == 5 || v->kind == 3) && !v->closed && mb_browser_media_answer_parse(s.c_str(), &ask, &grant)) {
      auto it = v->media_asks.find(ask);
      if (it != v->media_asks.end()) {
        View::MediaAsk ma = it->second;
        v->media_asks.erase(it);
        if (ma.args) ma.args->put_State(grant ? COREWEBVIEW2_PERMISSION_STATE_ALLOW : COREWEBVIEW2_PERMISSION_STATE_DENY);
        if (ma.deferral) ma.deferral->Complete();
      }
    }
    return;
  }
  // a browser's find in its page ("f" or "b" then what to find; "" its end): WebView2's own find (ICoreWebView2Find,
  // its dialog kept away, all matches shown), nothing run in the page; the same words again its next (or the one
  // before); none where this runtime has no find
  if (what == 9) {
    if (v->kind != 5 || !v->web) return;
    ComPtr<ICoreWebView2_28> w28;
    ComPtr<ICoreWebView2Find> f;
    if (FAILED(v->web.As(&w28)) || FAILED(w28->get_Find(&f)) || !f) {
      vlog("view %d: no find in this WebView2 runtime", vid);
      return;
    }
    if (t.size() < 2) {
      f->Stop();
      v->find_term.clear();
      return;
    }
    std::wstring term = t.substr(1);
    if (term == v->find_term) {
      if (t[0] == L'b') f->FindPrevious();
      else f->FindNext();
      return;
    }
    ComPtr<ICoreWebView2_2> w2;
    ComPtr<ICoreWebView2Environment> we;
    ComPtr<ICoreWebView2Environment15> e15;
    ComPtr<ICoreWebView2FindOptions> o;
    if (FAILED(v->web.As(&w2)) || FAILED(w2->get_Environment(&we)) || FAILED(we.As(&e15)) ||
        FAILED(e15->CreateFindOptions(&o)) || !o) {
      vlog("view %d: no find in this WebView2 runtime", vid);
      return;
    }
    o->put_FindTerm(term.c_str());
    o->put_IsCaseSensitive(FALSE);
    o->put_SuppressDefaultFindDialog(TRUE);
    o->put_ShouldHighlightAllMatches(TRUE);
    v->find_term = term;
    // (a find begun backwards: its match the one before where Start put it, as Apple's and Linux's begin)
    bool back = t[0] == L'b';
    f->Start(o.Get(), Callback<ICoreWebView2FindStartCompletedHandler>([vid, term, back](HRESULT r) -> HRESULT {
                       View *bv = find(vid);
                       ComPtr<ICoreWebView2_28> b28;
                       ComPtr<ICoreWebView2Find> bf;
                       if (back && SUCCEEDED(r) && bv && !bv->closed && bv->web && bv->find_term == term &&
                           SUCCEEDED(bv->web.As(&b28)) && SUCCEEDED(b28->get_Find(&bf)) && bf)
                         bf->FindPrevious();
                       return S_OK;
                     }).Get());
    return;
  }
  if (what == 1) {
    v->scripts.push_back(t);
    run_scripts(v);
  } else if (what == 2) {
    std::string m = utf8(t.c_str());
    v->touch = m.substr(0, m.find(' '));
    sync_hover_for_window(v->wid);
  } else if (what == 4) {
    v->covers.clear();
    std::string m = utf8(t.c_str());
    const char *s = m.c_str();
    char *end = NULL;
    for (double d = strtod(s, &end); end != s; d = strtod(s, &end)) {
      v->covers.push_back(d);
      s = end;
    }
    sync_hover_for_window(v->wid);
  }
}

// ---------------------------------------------------------------------------
// For the window (win_app.c) and the renderer (win_render.cpp)

extern "C" int mb_views_count(void) { return (int)views.size(); }

// The run's first frame done (win_app.c draw_frame): the views its first tree opened made now, as any opened since is
// at once (their box and backing, then their web view, its environment first where none is yet).
extern "C" void mb_views_after_first_frame(void) {
  std::vector<int> due;
  for (auto &kv : views)
    if (kv.second && kv.second->make_after_frame && !kv.second->closed) due.push_back(kv.first);
  for (int vid : due) {
    View *v = find(vid);
    if (!v || !v->make_after_frame || v->closed) continue;
    v->make_after_frame = false;
    vlog("view %d: opened in the first tree (kind %d), made after its first frame", vid, v->kind);
    if (!mb_render_dcomp()) {
      fail(v, "no composition to show it in", E_FAIL);
      continue;
    }
    if (!runtime_here()) {
      fail(v, "no WebView2 runtime", E_FAIL);
      continue;
    }
    if (!view_uses_default_env(v)) {
      ensure_web_visuals(v);
      make_web(v);
    } else {
      if (env_state >= 0) ensure_web_visuals(v);
      if (env_state == 2) make_web(v);
      else if (env_state == 0) make_env();
      else if (env_state < 0) fail(v, "no WebView2 environment", E_FAIL);
    }
    // (its place as last told: placed before it had a box)
    v = find(vid);
    if (v && !v->closed && v->placed) apply_place(v);
  }
  if (!due.empty()) mb_render_commit();
}

// whether the app draws something that takes a press over `v` at (x, y) (view_tell 4)
static bool covered_at(View *v, double x, double y) {
  const std::vector<double> &r = v->covers;
  for (size_t j = 0; j + 3 < r.size(); j += 4)
    if (x >= r[j] && x < r[j + 2] && y >= r[j + 1] && y < r[j + 3]) return true;
  return false;
}

// the view shown at (x, y), points from the client area's top left, the last stacked first (not where the app draws
// what takes a press over it; never a player's: a video takes no input, the app's clicks, wheel and keys over it, as
// the Mac's MBPlayerView. Its page took the mouse and with it the keys: Esc, Space, the wheel's zoom went to it)
static View *view_at_in(int wid, double x, double y) {
  View *top = NULL;
  for (auto &kv : views) {
    View *v = kv.second;
    if (top && top->z > v->z) continue;
    if (v->wid != wid || !v->shown || !v->placed || !v->comp || v->kind == 1 || v->touch == "through" ||
        web_not_ready_for_screen(v) || covered_at(v, x, y))
      continue;
    double x0 = fmax(v->cx0, v->x), y0 = fmax(v->cy0, v->y);
    double x1 = fmin(v->cx1, v->x + v->w), y1 = fmin(v->cy1, v->y + v->h);
    if (x >= x0 && x < x1 && y >= y0 && y < y1) top = v;
  }
  return top;
}

static View *view_at(double x, double y) { return view_at_in(mb_app_wid(), x, y); }

// The button (embed_flags.h MB_EMBED_BTN_*) a mouse message's press or release is of, 0 none.
extern "C" int mb_views_button_of(unsigned msg, uintptr_t wp) {
  switch (msg) {
    case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK: return MB_EMBED_BTN_L;
    case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_RBUTTONDBLCLK: return MB_EMBED_BTN_R;
    case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_MBUTTONDBLCLK: return MB_EMBED_BTN_M;
    case WM_XBUTTONDOWN: case WM_XBUTTONUP: case WM_XBUTTONDBLCLK:
      return GET_XBUTTON_WPARAM(wp) == XBUTTON2 ? MB_EMBED_BTN_X2 : MB_EMBED_BTN_X1;
    default: return 0;
  }
}

extern "C" int mb_views_pass_through(double x, double y) { return view_at(x, y) != NULL; }

// A mouse message of the window's, handed to the web view under it (or the one its button went down on): 1 when it
// took it (the app does not see it).
extern "C" int mb_views_input(unsigned msg, uintptr_t wp, intptr_t lp) {
  if (views.empty()) return 0;
  COREWEBVIEW2_MOUSE_EVENT_KIND kind;
  switch (msg) {
    case WM_MOUSEMOVE: kind = COREWEBVIEW2_MOUSE_EVENT_KIND_MOVE; break;
    case WM_LBUTTONDOWN: kind = COREWEBVIEW2_MOUSE_EVENT_KIND_LEFT_BUTTON_DOWN; break;
    case WM_LBUTTONUP: kind = COREWEBVIEW2_MOUSE_EVENT_KIND_LEFT_BUTTON_UP; break;
    case WM_LBUTTONDBLCLK: kind = COREWEBVIEW2_MOUSE_EVENT_KIND_LEFT_BUTTON_DOUBLE_CLICK; break;
    case WM_RBUTTONDOWN: kind = COREWEBVIEW2_MOUSE_EVENT_KIND_RIGHT_BUTTON_DOWN; break;
    case WM_RBUTTONUP: kind = COREWEBVIEW2_MOUSE_EVENT_KIND_RIGHT_BUTTON_UP; break;
    case WM_MBUTTONDOWN: kind = COREWEBVIEW2_MOUSE_EVENT_KIND_MIDDLE_BUTTON_DOWN; break;
    case WM_MBUTTONUP: kind = COREWEBVIEW2_MOUSE_EVENT_KIND_MIDDLE_BUTTON_UP; break;
    case WM_XBUTTONDOWN: kind = COREWEBVIEW2_MOUSE_EVENT_KIND_X_BUTTON_DOWN; break;
    case WM_XBUTTONUP: kind = COREWEBVIEW2_MOUSE_EVENT_KIND_X_BUTTON_UP; break;
    case WM_MOUSEWHEEL: kind = COREWEBVIEW2_MOUSE_EVENT_KIND_WHEEL; break;
    case WM_MOUSEHWHEEL: kind = COREWEBVIEW2_MOUSE_EVENT_KIND_HORIZONTAL_WHEEL; break;
    case WM_MOUSELEAVE: {
      View *h = find(hovered);
      hovered = 0;
      if (h && h->comp) h->comp->SendMouseInput(COREWEBVIEW2_MOUSE_EVENT_KIND_LEAVE, COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_NONE, 0, POINT{0, 0});
      return 0;
    }
    default: return 0;
  }
  POINT p = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
  if (msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL) ScreenToClient((HWND)mb_app_hwnd_now(), &p);
  double s = scale_now();
  p.y -= mb_app_top_inset_px(mb_app_wid());
  View *v = captured ? find(captured) : view_at(p.x / s, p.y / s);
  if (v && (v->wid < 0 || web_not_ready_for_screen(v))) {
    if (captured == v->vid) {
      captured = 0;
      captured_buttons = 0;
      ReleaseCapture();
    }
    v = NULL;
  } else if (v && v->wid != mb_app_wid()) {
    return 0;
  }
  if (hovered && (!v || v->vid != hovered)) {
    View *h = find(hovered);
    if (h && h->comp) h->comp->SendMouseInput(COREWEBVIEW2_MOUSE_EVENT_KIND_LEAVE, COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_NONE, 0, POINT{0, 0});
    hovered = 0;
  }
  if (!v || !v->comp) return 0;
  // (a person's own press on its page: the system's mouse, none a script makes)
  if (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN || msg == WM_XBUTTONDOWN ||
      msg == WM_LBUTTONDBLCLK) {
    note_input(v);
  }
  // the wheel's upright scroll over a page that gives it to the canvas (a page in a list of messages)
  if (msg == WM_MOUSEWHEEL && v->touch == "vertical") return 0;
  hovered = v->vid;
  UINT32 data = 0;
  if (msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL) data = (UINT32)(int32_t)GET_WHEEL_DELTA_WPARAM(wp);
  else if (msg == WM_XBUTTONDOWN || msg == WM_XBUTTONUP) data = GET_XBUTTON_WPARAM(wp);
  POINT q = {p.x - (LONG)lround(v->x * s), p.y - (LONG)lround(v->y * s)};
  v->comp->SendMouseInput(kind, (COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS)GET_KEYSTATE_WPARAM(wp), data, q);
  if (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN || msg == WM_XBUTTONDOWN) {
    // its keys: the page's until the canvas is clicked again
    if (!captured) {
      SetCapture((HWND)mb_app_hwnd_now());
      captured_buttons = 0;
    }
    captured = v->vid;
    captured_buttons |= mb_views_button_of(msg, wp);
    // (not on a non-activating embedded surface or an activateOnPress: false panel: the press reaches the page,
    // while keyboard focus stays where it was)
    if (mb_app_may_focus_on_press(v->wid)) {
      browser_focus_elsewhere(v);
      v->ctl->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
    }
  } else if (captured && (msg == WM_LBUTTONUP || msg == WM_RBUTTONUP || msg == WM_MBUTTONUP || msg == WM_XBUTTONUP)) {
    captured_buttons &= ~mb_views_button_of(msg, wp);
    if (!(GET_KEYSTATE_WPARAM(wp) & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON | MK_XBUTTON1 | MK_XBUTTON2))) {
      captured = 0;
      captured_buttons = 0;
      ReleaseCapture();
    }
  }
  return 1;
}

// The canvas pressed at (x, y) of the window in place, and given the keys: a focus still queued for a browser is let go
// of, unless the press is where that browser is about to show (none there yet to take it).
extern "C" void mb_views_window_left(int wid) {
  for (auto &kv : views)
    if (kv.second->wid == wid && kv.second->browser_focused) kv.second->focus_back = true;
}
extern "C" void mb_views_focus_back(int wid) {
  for (auto &kv : views) {
    View *v = kv.second;
    if (!v->focus_back || v->wid != wid || !v->ctl || web_not_ready_for_screen(v) || !browser_is_visible_now(v))
      continue;
    browser_take_focus(v);
    return;
  }
}

extern "C" int mb_web_owns_focus(int wid, void *hwnd) {
  HWND target = (HWND)hwnd;
  if (wid < 0 || !target) return 0;
  for (auto &kv : views) {
    View *v = kv.second;
    if (!v || v->closed || !is_web(v) || v->wid != wid || !v->ctl || !v->web_focused) continue;
    HWND parent = NULL;
    if (SUCCEEDED(v->ctl->get_ParentWindow(&parent)) && parent && IsChild(parent, target)) return 1;
  }
  return 0;
}

extern "C" void mb_views_canvas_pressed(double x, double y) {
  const View *on = NULL;
  for (auto &kv : views) {
    const View *v = kv.second;
    if (!v->pending_focus || v->comp || v->wid != mb_app_wid() || !v->shown || !v->placed || covered_at(kv.second, x, y))
      continue;
    if (x >= fmax(v->cx0, v->x) && x < fmin(v->cx1, v->x + v->w) && y >= fmax(v->cy0, v->y) &&
        y < fmin(v->cy1, v->y + v->h))
      on = v;
  }
  browser_focus_elsewhere(on);
}

extern "C" void mb_views_capture_lost(void) {
  captured = 0;
  captured_buttons = 0;
}

// Window `wid`'s web views given up the pointer (an embedded surface turned click-through, embed_flags.h): the one
// hovered and the one a button went down on told it left, the capture that press took let go.
extern "C" int mb_views_clear_pointer(int wid) {
  View *h = find(hovered), *c = find(captured);
  int lh = 0, lc = 0;
  int release = mb_embed_views_drop(wid, &hovered, h ? h->wid : -1, &captured, c ? c->wid : -1, &lh, &lc);
  int held = release ? captured_buttons : 0;
  if (release) captured_buttons = 0;
  if (lh && h->comp) h->comp->SendMouseInput(COREWEBVIEW2_MOUSE_EVENT_KIND_LEAVE, COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_NONE, 0, POINT{0, 0});
  if (lc && c->comp) c->comp->SendMouseInput(COREWEBVIEW2_MOUSE_EVENT_KIND_LEAVE, COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_NONE, 0, POINT{0, 0});
  HWND w = (HWND)mb_app_hwnd_of(wid);
  if (release && w && GetCapture() == w) ReleaseCapture();
  return held;
}

// The pointer's shape over a web view (its page's), or NULL over the canvas.
extern "C" void *mb_views_cursor(double x, double y) {
  View *v = view_at(x, y);
  return v ? (void *)v->cursor : NULL;
}

// The window in place's scale changed: each web view in it drawn at it, placed again.
extern "C" void mb_views_rescale(void) {
  for (auto &kv : views) {
    View *v = kv.second;
    if (v->wid != mb_app_wid()) continue;
    ComPtr<ICoreWebView2Controller3> c3;
    if (v->ctl && SUCCEEDED(v->ctl.As(&c3))) c3->put_RasterizationScale(v->raster = scale_now());
    if (v->placed) apply_place(v);
  }
}

// What the app awaits of the views, told as it came (f: host_native.pion's set_outside; NULL: dropped).
extern "C" void mb_views_tell(mb_outside_fn f) {
  while (!told.empty()) {
    std::pair<int, int> t = told.front();
    told.pop_front();
    if (f) f(MB_OUTSIDE_VIEW, t.first, t.second);
  }
  while (!grabs.empty()) {
    std::pair<int, int> t = grabs.front();
    grabs.pop_front();
    if (f) f(MB_OUTSIDE_GRAB, t.first, t.second);
  }
  while (!stoods.empty()) {
    int id = stoods.front();
    stoods.pop_front();
    View *v = find(id);
    if (f) f(MB_OUTSIDE_STOOD, id, v && v->stood_state == 2 ? 2 : 0);
  }
}

// What came from the views that the app has not had (win.h), asked as each frame begins: what is to be told of one (told,
// grabs, stoods: told at every frame), and each view's words as win_suspend.h's mb_win_said_new has them (one come
// since, or some taken and more waiting): a view whose words nobody takes makes no frame but as one comes.
// (`wid`: that window's views alone, an embedded surface's, each building for its own; -1 every window's)
static int views_said(int wid) {
  int said_new = 0;
  std::vector<int> web_retry;
  for (auto &kv : views) {
    View *v = kv.second;
    if (wid >= 0 && v->wid != wid) continue;
    if (v->player && v->player->layer_waiting && !v->closed && !v->failed && v->wid >= 0 &&
        mb_render_device() && (mb_render_views_visual_of(v->wid) || !mb_render_views_retrying(v->wid))) {
      stack(v);
      if (v->placed) apply_place(v);
      mb_render_commit_soon();
    }
    if (is_web(v) && v->comp && !v->closed && !v->failed && v->wid >= 0 && v->placed && web_needs_visual_bind(v)) {
      void *under = mb_render_views_visual_of(v->wid);
      if (under && under != v->visual_retry_under) {
        v->visual_retry_under = under;
        v->handoff_tries = 0;
        web_retry.push_back(v->vid);
      }
    }
    if (!v->closed && mb_win_said_new(&v->said_seen, v->said_arrived, v->said.size())) said_new = 1;
  }
  if (!web_retry.empty()) {
    for (int vid : web_retry) {
      View *v = find(vid);
      if (v && !v->closed && !v->failed && v->wid >= 0 && v->placed && web_needs_visual_bind(v)) apply_place(v);
    }
    mb_render_commit_soon();
  }
  return said_new;
}
extern "C" int mb_views_waiting(void) {
  return views_said(-1) || !told.empty() || !grabs.empty() || !stoods.empty();
}
extern "C" int mb_views_said_in(int wid) { return views_said(wid); }

// Whether a view is still opening (neither loaded nor failed) or its picture is being taken: a scripted snapshot
// waits for it.
extern "C" int mb_views_busy(void) {
  for (auto &kv : views) {
    View *v = kv.second;
    if ((!v->loaded && !v->failed) || v->snapping) return 1;
  }
  return 0;
}

// A snapshot is about to be taken: every page loaded has its picture taken anew.
extern "C" void mb_views_snap_all(void) {
  for (auto &kv : views) refresh_snap(kv.second);
}

// The views' pictures (white where a page has none yet) into `out` (w × h premultiplied BGRA, zeroed), at their rects
// within their clips, as they are stacked.
extern "C" void mb_views_draw_under(uint8_t *out, int w, int h, double scale) {
  // (as they are stacked: the one over the others drawn last)
  std::vector<View *> order;
  for (auto &kv : views)
    if (kv.second->wid == mb_app_wid()) order.push_back(kv.second);
  std::sort(order.begin(), order.end(), [](View *a, View *b) { return a->z < b->z; });
  for (View *v : order) {
    if (!v->shown || !v->placed || v->w <= 0 || v->h <= 0) continue;
    double rx = v->x * scale, ry = v->y * scale, rw = v->w * scale, rh = v->h * scale;
    int x0 = (int)lround(fmax(v->cx0, v->x) * scale), y0 = (int)lround(fmax(v->cy0, v->y) * scale);
    int x1 = (int)lround(fmin(v->cx1, v->x + v->w) * scale), y1 = (int)lround(fmin(v->cy1, v->y + v->h) * scale);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > w) x1 = w;
    if (y1 > h) y1 = h;
    for (int y = y0; y < y1; y++) {
      uint8_t *d = out + ((size_t)y * w + x0) * 4;
      int sy = v->snap_h ? (int)((y + 0.5 - ry) / rh * v->snap_h) : 0;
      if (sy < 0) sy = 0;
      if (sy >= v->snap_h) sy = v->snap_h - 1;
      for (int x = x0; x < x1; x++, d += 4) {
        if (v->kind == 4) {
          // (a stream's picture is the system's, not taken: black, as its layer before a frame)
          d[0] = d[1] = d[2] = 0;
        } else if (v->snap_w) {
          int sx = (int)((x + 0.5 - rx) / rw * v->snap_w);
          if (sx < 0) sx = 0;
          if (sx >= v->snap_w) sx = v->snap_w - 1;
          const uint8_t *s = &v->snap[((size_t)sy * v->snap_w + sx) * 4];
          // over white
          int k = 255 - s[3];
          d[0] = (uint8_t)(s[0] + k);
          d[1] = (uint8_t)(s[1] + k);
          d[2] = (uint8_t)(s[2] + k);
        } else if (v->kind == 1) {
          d[0] = d[1] = d[2] = 0;
        } else {
          d[0] = d[1] = d[2] = 255;
        }
        d[3] = 255;
      }
    }
  }
}

// Window `wid` closing (win_app.c win_closed), before what it drew is let go of: each view in it taken off its views
// and hidden, its web view's window the first's, under no window's till the app closes it (as it lets go of what the
// window showed) or another window's frames place it.
extern "C" void mb_views_forget(int wid) {
  win_hidden.erase(wid);
  win_preparing.erase(wid);
  IDCompositionVisual *under = (IDCompositionVisual *)mb_render_views_visual_of(wid);
  for (auto &kv : views) {
    View *v = kv.second;
    if (v->wid != wid) continue;
    if (under && v->box) under->RemoveVisual(v->box.Get());
    v->visual_stacked = false;
    v->visual_retry_under = NULL;
    if (v->ctl && !v->hidden_parent_hwnd) web_park_detached(v);
    if (captured == v->vid) {
      captured = 0;
      ReleaseCapture();
    }
    while (!v->downloads.empty()) {
      int id = v->downloads.begin()->first;
      download_event(v, id, L"cancelled", 0, L"");
      download_end(v, id, false, true);
    }
    clear_hover_view(v);
    v->wid = -1;
    apply_visibility(v);
  }
  mb_render_commit();
}

extern "C" void mb_views_window_visible(int wid, int visible) {
  if (wid < 0) return;
  bool hidden = visible == 0;
  auto it = win_hidden.find(wid);
  bool was_hidden = it != win_hidden.end() && it->second;
  win_hidden[wid] = hidden;
  // (told again with nothing changed: only what a web view still in its hidden parent waits for, as a window is told
  // shown (WM_SHOWWINDOW) before Windows has it so, and again after)
  for (auto &kv : views) {
    View *v = kv.second;
    if (v->wid != wid || (was_hidden == hidden && !web_needs_parent_handoff(v) && !web_needs_visual_bind(v))) continue;
    v->handoff_tries = 0;
    if (v->placed && web_needs_visual_bind(v)) {
      apply_place(v);
      if (v->wid != mb_app_wid()) {
        sync_hover_for_window(v->wid);
        mb_render_commit();
      }
    } else {
      apply_visibility(v);
    }
  }
}

extern "C" void mb_views_prepare(int wid, int on) {
  if (wid < 0) return;
  if (on) win_preparing.insert(wid);
  else if (!win_preparing.erase(wid)) return;
  std::vector<int> here;
  for (auto &kv : views)
    if (kv.second->wid == wid && is_web(kv.second)) here.push_back(kv.first);
  for (int vid : here) {
    View *v = find(vid);
    if (!v) continue;
    page_undrawn(v);
    apply_visibility(v);
  }
}

// A frame of page `v` asked for: a picture of it, let go of, is WebView2's one word that it has drawn since it was told
// it shows. One that fails (its page left meanwhile) is asked again as it is next looked at.
static void ask_drawn(View *v) {
  ComPtr<IStream> st;
  if (FAILED(CreateStreamOnHGlobal(NULL, TRUE, &st))) return;
  int vid = v->vid;
  unsigned gen = v->drawn_gen;
  v->drawn_state = 1;
  HRESULT hr = v->web->CapturePreview(
      COREWEBVIEW2_CAPTURE_PREVIEW_IMAGE_FORMAT_JPEG, st.Get(),
      Callback<ICoreWebView2CapturePreviewCompletedHandler>([vid, gen, st](HRESULT r) -> HRESULT {
        View *v = find(vid);
        if (!v || v->closed || v->drawn_gen != gen || v->drawn_state != 1) return S_OK;
        v->drawn_state = SUCCEEDED(r) ? 2 : 0;
        if (v->drawn_state == 2) mb_app_prepared_look();
        return S_OK;
      }).Get());
  if (FAILED(hr) && (v = find(vid)) != NULL && v->drawn_gen == gen && v->drawn_state == 1) v->drawn_state = 0;
}

extern "C" int mb_views_prepared(int wid) {
  int all = 1;
  std::vector<int> here;
  for (auto &kv : views)
    if (kv.second->wid == wid && is_web(kv.second)) here.push_back(kv.first);
  for (int vid : here) {
    View *v = find(vid);
    // (nothing of it to come: put away by the app, of no size, or its web view, page or browser process gone)
    if (!v || v->closed || put_away(v) || v->w <= 0 || v->h <= 0 || v->failed || v->browser_ended || v->error_kind == 3)
      continue;
    if (v->drawn_state == 2) continue;
    all = 0;
    // (its web view still being made, or its first page still on its way: nothing of its own to draw yet)
    if (v->drawn_state == 0 && v->web && v->is_visible && (v->loaded || !v->loading)) ask_drawn(v);
  }
  return all;
}

extern "C" int mb_views_stream_of(int vid) {
  View *v = find(vid);
  return (v && v->kind == 4 && v->sid > 0) ? v->sid : 0;
}

// Detaches and releases all DComp visuals owned by live native views before D3D11/DComp device teardown (TDR).
extern "C" void mb_views_device_lost(void) {
  for (auto &kv : views) {
    View *v = kv.second;
    if (!v) continue;
    if (v->comp) {
      v->comp->put_RootVisualTarget(NULL);
      v->visual_bind_due = true;
    }
    if (v->kind == 4 && v->sid > 0) mb_stream_attach(v->sid, NULL);
    if (v->kind == 1 && v->player) win_player_device_lost(v);
    release_view_visuals(v);
  }
}

// Recreates and reattaches DComp visuals for all live native views after D3D11/DComp device rebuild (TDR).
extern "C" void mb_views_device_restored(void) {
  IDCompositionDevice *dc = (IDCompositionDevice *)mb_render_dcomp();
  if (!dc && !mb_render_device()) return;
  for (auto &kv : views) {
    View *v = kv.second;
    if (!v || v->closed || v->wid < 0) continue;
    if (v->player) {
      stack(v);
      win_player_device_restored(v);
      if (v->placed) apply_place(v);
      continue;
    }
    if (!dc) continue;
    IDCompositionVisual *under = (IDCompositionVisual *)mb_render_views_visual_of(v->wid);
    if (!under) continue;
    if (is_web(v)) {
      // (its box, backing (its colour drawn again) and content made again, as it opened; one that failed with no web
      // view, none to come, none)
      if (v->make_after_frame || (v->failed && !v->ctl) || !ensure_web_visuals(v)) continue;
    } else {
      if (!create_view_visuals(v)) continue;
      stack(v);
    }
    if (v->comp) web_ensure_visual_target(v);
    if (v->kind == 4 && v->sid > 0) mb_stream_attach(v->sid, v->content.Get());
    if (v->placed) apply_place(v);
  }
  mb_render_commit();
}

// Test-only UI-thread teardown of views and WebView2 COM objects before CoUninitialize().
// Standalone quit ends via TerminateProcess (preserving the 2s failsafe and avoiding static destructors).
// Not called in production and not part of the embedded DLL public C ABI.
extern "C" void mb_views_shutdown(void) {
  kept_end();
  std::vector<int> vids;
  for (auto &kv : views) vids.push_back(kv.first);
  for (int vid : vids) mb_host_view_close(vid);
  if (handoff_timer) KillTimer(NULL, handoff_timer);
  handoff_timer = 0;
  for (auto &kv : stopping_downloads) {
    KillTimer(NULL, kv.first);
    if (kv.second) {
      kv.second->deadline = 0;
      if (kv.second->has_state && kv.second->op) kv.second->op->remove_StateChanged(kv.second->state);
      kv.second->has_state = false;
      kv.second->op.Reset();
      kv.second->args.Reset();
      kv.second->deferred.Reset();
      if (kv.second->target) {
        auto *target = kv.second->target;
        kv.second->target = nullptr;
        download_cleanup(0, 0, target, false);
      }
    }
  }
  stopping_downloads.clear();
  std::vector<std::shared_ptr<WinCookieJob>> pending_jobs;
  for (auto &kv : win_cookie_queues) {
    for (auto &j : kv.second)
      if (j && !j->finished) pending_jobs.push_back(j);
  }
  for (auto &kv : kept_cookie_waiters) {
    for (auto &j : kv.second)
      if (j && !j->finished) pending_jobs.push_back(j);
  }
  for (auto &j : ephemeral_cookie_waiters) {
    if (j && !j->finished) pending_jobs.push_back(j);
  }
  win_cookie_queues.clear();
  kept_cookie_waiters.clear();
  ephemeral_cookie_waiters.clear();
  for (auto &j : pending_jobs) {
    ComPtr<ICoreWebView2Controller> c = std::move(j->temp_ctrl);
    HWND h = j->temp_hwnd;
    j->temp_hwnd = NULL;
    j->held_kept_op = false;
    if (c) {
      c->Close();
      c.Reset();
    }
    if (h) DestroyWindow(h);
    if (!j->finished) win_cookie_finish_err(j, "shutdown");
  }
  while (!win_cookie_delete_retries.empty()) {
    auto it = win_cookie_delete_retries.begin();
    UINT_PTR id = it->first;
    auto job = it->second.job.lock();
    KillTimer(NULL, id);
    if (job && job->delete_retry_timer == id) job->delete_retry_timer = 0;
    win_cookie_delete_retries.erase(it);
    if (job && !job->finished) win_cookie_finish_err(job, "shutdown");
  }
  while (!win_kept_anchors.empty()) win_kept_anchor_close(std::string(win_kept_anchors.begin()->first), "");
  while (!win_cookie_pending_closes.empty()) {
    std::vector<WinCookieDeferredClose *> pending_closes(
        win_cookie_pending_closes.begin(), win_cookie_pending_closes.end());
    win_cookie_pending_closes.clear();
    for (WinCookieDeferredClose *d : pending_closes) {
      ComPtr<ICoreWebView2Controller> c = std::move(d->ctrl);
      HWND h = d->hwnd;
      d->hwnd = NULL;
      d->held_kept_op = false;
      d->next_qkey.clear();
      if (c) {
        c->Close();
        c.Reset();
      }
      if (h) DestroyWindow(h);
    }
  }
  kept_cookie_ops_active.clear();
  for (auto &kv : win_ephemeral_anchors) kv.second.close();
  win_ephemeral_anchors.clear();
  for (auto &kv : kept_dying) {
    ComPtr<ICoreWebView2Environment5> e5;
    if (kv.second.env && SUCCEEDED(kv.second.env.As(&e5)) && e5) e5->remove_BrowserProcessExited(kv.second.tok);
  }
  kept_dying.clear();
  while (!kept_procs.empty()) kept_proc_take(std::string(kept_procs.begin()->first));
  kept_shared.clear();
  kept_freed.clear();
  kept_envs.clear();
  unbridged_env.Reset();
  unbridged_env_state = 0;
  env.Reset();
  env_state = 0;
}
