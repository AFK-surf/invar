// Stage 2a Standalone Win32 Host Spike (`examples/embed_host/host_win.c`):
// Proves an ordinary Windows Win32 host (owning its own message loop and
// top-level HWNDs — NEVER calling mb_host_run) can LoadLibrary a Pion+Invar
// cdylib DLL and pass all 5 Windows embed gates:
//   1. Two independent D3D11/WARP child HWNDs render live frames in two host HWNDs
//   2. Chinese Unicode WM_CHAR input + VK_RETURN on_submit updates Pion state
//   3. Detaching surface #1 leaves surface #2 alive & rendering fresh frames
//   4. 50 consecutive attach/detach cycles succeed with zero leaks/crashes
//   5. Parent HWND close never calls exit(0) or PostQuitMessage(0)

#define UNICODE
#define _UNICODE
#include <windows.h>
#define COBJMACROS
#include <d3d11.h>
#include <dxgi1_2.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#pragma comment(lib, "advapi32.lib")
#include "../../packages/host/native/win_overlay.h"
#include "../../packages/host/tests/win_import_fixture.h"

typedef int (*init_fn)(void);
typedef int (*attach_fn)(void *parent_hwnd, const char *label, int clear_bg);
typedef int (*attach_tex_mode_fn)(const char *label);
typedef void (*detach_fn)(int wid);
typedef void *(*view_fn)(int wid);
typedef int (*frames_fn)(int wid);
typedef int (*set_mode_fn)(int wid, int mode);
typedef int (*read_px_fn)(int wid, int x, int y, int ch);
typedef int (*read_3d_px_fn)(int wid, int msaa, int x, int y, int ch);
typedef int (*has_str_fn)(int wid, const char *expected);
typedef void (*focus_fn)(int wid, int on);
typedef void (*poke_fn)(int wid);
typedef int32_t (*inject_vk_fn)(int32_t wid, uint32_t vk, uint32_t lparam, int32_t is_up);
typedef void (*tick_fn)(void);
typedef void (*pump_fn)(int on);
// the host's receipt of a surface's next frame presented (win.h mb_embed_request_presented), the library's own calls
typedef void (*presented_fn)(int32_t wid, uint64_t ticket);
typedef void (*set_presented_fn)(presented_fn fn);
typedef uint64_t (*request_presented_fn)(int32_t wid);
typedef void (*cancel_presented_fn)(int32_t wid, uint64_t ticket);
typedef int32_t (*present_now_fn)(int32_t wid);
// win.h mb_embed_present_now_ex / mb_embed_clear_visual
typedef int32_t (*present_now_ex_fn)(int32_t wid, uint32_t flags);
typedef int32_t (*clear_visual_fn)(int32_t wid);
#define EMBED_PRESENT_NO_DWM_FLUSH 1u
// win.h mb_embed_set_bounds / mb_embed_set_root_cloaked; embed_flags.h MB_EMBED_PRESENT_SYNC_PARENT
typedef int32_t (*set_bounds_fn)(int32_t wid, int32_t x, int32_t y, int32_t w, int32_t h);
typedef int32_t (*set_root_cloaked_fn)(int32_t wid, int32_t cloaked);
typedef int32_t (*set_capture_owner_fn)(int32_t wid, void *top_level_hwnd);
#define EMBED_PRESENT_SYNC_PARENT 2u
#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011u
#endif
#ifndef WDA_MONITOR
#define WDA_MONITOR 0x00000001u
#endif
// dwmapi's DwmGetWindowAttribute / DwmSetWindowAttribute / DwmFlush, loaded by name (the host links user32 and gdi32 only)
typedef HRESULT(WINAPI *dwm_get_attr_fn)(HWND h, DWORD attr, PVOID out, DWORD size);
typedef HRESULT(WINAPI *dwm_set_attr_fn)(HWND h, DWORD attr, LPCVOID in, DWORD size);
typedef HRESULT(WINAPI *dwm_flush_fn)(void);
#define HOST_DWMWA_TRANSITIONS_FORCEDISABLED 3
#define HOST_DWMWA_CLOAKED 14
static dwm_get_attr_fn dwm_get_attr;
static dwm_set_attr_fn dwm_set_attr;
static dwm_flush_fn dwm_flush;
// The state of this user's Windows Graphics Capture service (CaptureService_<session>), 0 where there is none to see.
static DWORD capture_service_state(void) {
  static BYTE list[256 * 1024];  // the most the call takes
  DWORD need = 0, n = 0, state = 0;
  SC_HANDLE all = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT | SC_MANAGER_ENUMERATE_SERVICE);
  if (!all) return 0;
  EnumServicesStatusExW(all, SC_ENUM_PROCESS_INFO, SERVICE_TYPE_ALL, SERVICE_STATE_ALL, list, sizeof list, &need, &n,
                        NULL, NULL);
  const ENUM_SERVICE_STATUS_PROCESSW *s = (const ENUM_SERVICE_STATUS_PROCESSW *)list;
  for (DWORD i = 0; i < n; i++) {
    if (!wcsncmp(s[i].lpServiceName, L"CaptureService_", 15)) state = s[i].ServiceStatusProcess.dwCurrentState;
  }
  CloseServiceHandle(all);
  return state;
}

// The capture service still runs with nothing captured: a stream started as it stops could wait 120 s for it.
static int capture_service_stays(const char *after) {
  DWORD state = SERVICE_RUNNING, until = GetTickCount() + 300;
  while ((LONG)(until - GetTickCount()) > 0 && state == SERVICE_RUNNING) {
    state = capture_service_state();
    Sleep(5);
  }
  printf("Gate 17 capture service after %s: state %lu\n", after, (unsigned long)state);
  if (state == SERVICE_RUNNING || !state) return 1;
  fprintf(stderr, "FAIL: Gate 17 the capture service was let go of after %s (state %lu)\n", after, (unsigned long)state);
  return 0;
}

// Solid-color marker window for Gate 17 display capture content/exclusion checks.
static COLORREF g_cap_marker_color = RGB(0, 255, 0);
static LRESULT CALLBACK cap_marker_wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (m == WM_PAINT) {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    RECT rc;
    GetClientRect(h, &rc);
    HBRUSH br = CreateSolidBrush(g_cap_marker_color);
    FillRect(dc, &rc, br);
    DeleteObject(br);
    EndPaint(h, &ps);
    return 0;
  }
  return DefWindowProcW(h, m, w, l);
}
// whether window `h` is cloaked now (-1: not known, which no check takes for either)
static int host_cloaked(HWND h) {
  DWORD v = 0;
  if (!dwm_get_attr || FAILED(dwm_get_attr(h, HOST_DWMWA_CLOAKED, &v, sizeof v))) return -1;
  return v != 0 ? 1 : 0;
}

static int read_child_pixel_rgb(HWND child, int dip_x, int dip_y, int *out_r, int *out_g, int *out_b) {
  UINT dpi = GetDpiForWindow(child);
  if (dpi == 0) dpi = 96;
  POINT pt = {MulDiv(dip_x, (int)dpi, 96), MulDiv(dip_y, (int)dpi, 96)};
  ClientToScreen(child, &pt);
  HDC screenDC = GetDC(NULL);
  if (!screenDC) return 0;
  HDC memDC = CreateCompatibleDC(screenDC);
  BITMAPINFO bmi;
  ZeroMemory(&bmi, sizeof bmi);
  bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bmi.bmiHeader.biWidth = 1;
  bmi.bmiHeader.biHeight = -1;
  bmi.bmiHeader.biPlanes = 1;
  bmi.bmiHeader.biBitCount = 32;
  bmi.bmiHeader.biCompression = BI_RGB;
  unsigned char *bits = NULL;
  HBITMAP dib = CreateDIBSection(memDC, &bmi, DIB_RGB_COLORS, (void **)&bits, NULL, 0);
  if (!dib || !bits) {
    if (dib) DeleteObject(dib);
    DeleteDC(memDC);
    ReleaseDC(NULL, screenDC);
    return 0;
  }
  HGDIOBJ oldBmp = SelectObject(memDC, dib);
  BOOL ok = BitBlt(memDC, 0, 0, 1, 1, screenDC, pt.x, pt.y, SRCCOPY);
  SelectObject(memDC, oldBmp);
  if (ok) {
    *out_r = (int)bits[2];
    *out_g = (int)bits[1];
    *out_b = (int)bits[0];
  }
  DeleteObject(dib);
  DeleteDC(memDC);
  ReleaseDC(NULL, screenDC);
  return ok ? 1 : 0;
}

static double now_ms(void) {
  LARGE_INTEGER at, per_s;
  QueryPerformanceCounter(&at);
  QueryPerformanceFrequency(&per_s);
  return (double)at.QuadPart * 1000.0 / (double)per_s.QuadPart;
}

// What the receipts told: each (wid, ticket) in order and when, how many inside a call of the host's into the library
// (none of the calls the gate makes runs a loop, so none may: the receipt comes from the embed message window's own
// message or timer, as the host's loop dispatches it), and a surface to detach from inside its own receipt.
#define RC_MAX 64
static int rc_n, rc_in_call, rc_told_in_call, rc_detach_wid;
static int rc_wids[RC_MAX];
static uint64_t rc_ts[RC_MAX];
static double rc_at[RC_MAX];
static detach_fn rc_detach;
static void rc_told(int32_t wid, uint64_t ticket) {
  if (rc_n < RC_MAX) {
    rc_wids[rc_n] = wid;
    rc_ts[rc_n] = ticket;
    rc_at[rc_n] = now_ms();
  }
  rc_n++;
  if (rc_in_call) rc_told_in_call++;
  if (rc_detach_wid == wid) {
    rc_detach_wid = 0;
    rc_detach(wid);
  }
}
// How many times (wid, ticket) was told since rc_n was last set to 0.
static int rc_count(int wid, uint64_t ticket) {
  int c = 0;
  for (int i = 0; i < rc_n && i < RC_MAX; i++)
    if (rc_wids[i] == wid && rc_ts[i] == ticket) c++;
  return c;
}
// Each one told since then, for a failure: its surface, its ticket, and how long after `hid` and after `freed` it came
// (ms, negative before).
static void rc_list(double hid, double freed) {
  for (int i = 0; i < rc_n && i < RC_MAX; i++)
    fprintf(stderr, "  told wid=%d ticket=%llu %+.1f ms from the minimize, %+.1f ms from the device done\n", rc_wids[i],
            (unsigned long long)rc_ts[i], rc_at[i] - hid, rc_at[i] - freed);
}

static int g_quit_seen = 0;

// ---- Between the library and the system ----
// Gate 9 (3d, 3e) has the device busy, or one of what tells the library that a window is back kept from it, without a
// switch in the library: the host stands in for the system in its own process. In the library's import table for
// SetWinEventHook and SetTimer, in DXGI's swap chains for Present and Present1, before a child window for its messages.

// The system telling that a window is restored: how often it did of `sys_event_root`, told on unless kept from it.
static WINEVENTPROC sys_event_proc;
static HWND sys_event_root;
static int sys_event_mute, sys_events;
static void CALLBACK sys_event(HWINEVENTHOOK hook, DWORD event, HWND h, LONG obj, LONG child, DWORD tid, DWORD at) {
  if (event == EVENT_SYSTEM_MINIMIZEEND && h && h == sys_event_root && obj == OBJID_WINDOW && child == CHILDID_SELF)
    sys_events++;
  if (!sys_event_mute && sys_event_proc) sys_event_proc(hook, event, h, obj, child, tid, at);
}
typedef HWINEVENTHOOK(WINAPI *set_event_hook_fn)(DWORD, DWORD, HMODULE, WINEVENTPROC, DWORD, DWORD, DWORD);
static set_event_hook_fn sys_set_event_hook;
static HWINEVENTHOOK WINAPI sys_hook(DWORD lo, DWORD hi, HMODULE m, WINEVENTPROC f, DWORD pid, DWORD tid, DWORD flags) {
  if (lo == EVENT_SYSTEM_MINIMIZESTART && hi == EVENT_SYSTEM_MINIMIZEEND) {
    sys_event_proc = f;
    f = sys_event;
  }
  return sys_set_event_hook(lo, hi, m, f, pid, tid, flags);
}

// A timer set for later than any frame's beat (a look a second on, not a retry or the event's own look 50 ms on): how
// often one came due, or kept from coming due at all.
#define SYS_SLOW_MS 200u
static HWND sys_slow_h;
static UINT_PTR sys_slow_id;
static int sys_timer_mute, sys_timers;
typedef UINT_PTR(WINAPI *set_timer_fn)(HWND, UINT_PTR, UINT, TIMERPROC);
static set_timer_fn sys_set_timer;
static UINT_PTR WINAPI sys_timer(HWND h, UINT_PTR id, UINT ms, TIMERPROC f) {
  if (ms > SYS_SLOW_MS) {
    sys_slow_h = h;
    sys_slow_id = id;
    if (sys_timer_mute) ms = USER_TIMER_MAXIMUM;
  } else if (h == sys_slow_h && id == sys_slow_id) {
    sys_slow_h = NULL;
  }
  return sys_set_timer(h, id, ms, f);
}
// (one kept from coming due comes due as they no longer are: the library waits for it)
static void sys_mute_timers(int on) {
  if (sys_timer_mute && !on && sys_slow_h) {
    sys_set_timer(sys_slow_h, sys_slow_id, USER_TIMER_MINIMUM, NULL);
    sys_slow_h = NULL;
  }
  sys_timer_mute = on;
}

// `name` as `lib` imports it from user32 taken by `ours`: what it was, NULL where it imports none.
static void *sys_import(HMODULE lib, const char *name, void *ours) {
  BYTE *at = (BYTE *)lib;
  IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(at + ((IMAGE_DOS_HEADER *)at)->e_lfanew);
  IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
  if (!dir.VirtualAddress) return NULL;
  for (IMAGE_IMPORT_DESCRIPTOR *d = (IMAGE_IMPORT_DESCRIPTOR *)(at + dir.VirtualAddress); d->Name; d++) {
    if (_stricmp((const char *)(at + d->Name), "user32.dll") != 0 || !d->OriginalFirstThunk) continue;
    IMAGE_THUNK_DATA *n = (IMAGE_THUNK_DATA *)(at + d->OriginalFirstThunk);
    IMAGE_THUNK_DATA *f = (IMAGE_THUNK_DATA *)(at + d->FirstThunk);
    for (; n->u1.AddressOfData; n++, f++) {
      if (IMAGE_SNAP_BY_ORDINAL(n->u1.Ordinal)) continue;
      if (strcmp((const char *)((IMAGE_IMPORT_BY_NAME *)(at + n->u1.AddressOfData))->Name, name) != 0) continue;
      DWORD was;
      if (!VirtualProtect(&f->u1.Function, sizeof f->u1.Function, PAGE_READWRITE, &was)) return NULL;
      void *had = (void *)f->u1.Function;
      f->u1.Function = (ULONG_PTR)ours;
      VirtualProtect(&f->u1.Function, sizeof f->u1.Function, was, &was);
      return had;
    }
  }
  return NULL;
}
static int sys_stand_in(HMODULE lib) {
  sys_set_event_hook = (set_event_hook_fn)sys_import(lib, "SetWinEventHook", (void *)sys_hook);
  sys_set_timer = (set_timer_fn)sys_import(lib, "SetTimer", (void *)sys_timer);
  return sys_set_event_hook != NULL && sys_set_timer != NULL;
}

// The device busy for one surface once `sys_busy` is set: each Present of its swap chain that would not wait refused
// (`sys_refused` of them), as DXGI does. Its chain is the first presented once a frame of the surface has begun, not
// the first of all: another surface may still be presenting again a frame that DXGI itself refused.
static int sys_busy, sys_refused;
static void *sys_busy_chain;
static frames_fn sys_busy_frames;
static int sys_busy_wid, sys_busy_from;
static void sys_make_busy(frames_fn frames, int wid) {
  sys_busy_frames = frames;
  sys_busy_wid = wid;
  sys_busy_from = frames(wid);
  sys_busy_chain = NULL;
  sys_refused = 0;
  sys_busy = 1;
}
static int sys_refuses(void *chain, UINT flags) {
  if (!sys_busy || !(flags & DXGI_PRESENT_DO_NOT_WAIT)) return 0;
  if (!sys_busy_chain) {
    if (sys_busy_frames(sys_busy_wid) == sys_busy_from) return 0;
    sys_busy_chain = chain;
  }
  if (chain != sys_busy_chain) return 0;
  sys_refused++;
  return 1;
}
typedef HRESULT(STDMETHODCALLTYPE *present_fn)(IDXGISwapChain1 *, UINT, UINT);
typedef HRESULT(STDMETHODCALLTYPE *present1_fn)(IDXGISwapChain1 *, UINT, UINT, const DXGI_PRESENT_PARAMETERS *);
static struct {
  IDXGISwapChain1Vtbl *of;
  present_fn present;
  present1_fn present1;
} sys_chains[2];  // (a composed chain's and a window's: one table, or one each)
static int sys_chain_of(IDXGISwapChain1 *c) { return c->lpVtbl == sys_chains[0].of ? 0 : 1; }
static HRESULT STDMETHODCALLTYPE sys_present(IDXGISwapChain1 *c, UINT sync, UINT flags) {
  if (sys_refuses(c, flags)) return DXGI_ERROR_WAS_STILL_DRAWING;
  return sys_chains[sys_chain_of(c)].present(c, sync, flags);
}
static HRESULT STDMETHODCALLTYPE sys_present1(IDXGISwapChain1 *c, UINT sync, UINT flags,
                                              const DXGI_PRESENT_PARAMETERS *pp) {
  if (sys_refuses(c, flags)) return DXGI_ERROR_WAS_STILL_DRAWING;
  return sys_chains[sys_chain_of(c)].present1(c, sync, flags, pp);
}
static int sys_take_chain(int k, IDXGISwapChain1 *c) {
  IDXGISwapChain1Vtbl *t = c->lpVtbl;
  if (t->Present == sys_present) return 1;
  DWORD was;
  if (!VirtualProtect(t, sizeof *t, PAGE_READWRITE, &was)) return 0;
  sys_chains[k].of = t;
  sys_chains[k].present = t->Present;
  sys_chains[k].present1 = t->Present1;
  t->Present = sys_present;
  t->Present1 = sys_present1;
  VirtualProtect(t, sizeof *t, was, &was);
  return 1;
}
// DXGI's tables found by a chain of each kind made on the library's device.
static int sys_take_presents(ID3D11Device *dev) {
  static const GUID iid_device = {0x54ec77fa, 0x1377, 0x44e6, {0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c}};
  static const GUID iid_factory2 = {0x50c83a1c, 0xe072, 0x4c48, {0x87, 0xb0, 0x36, 0x30, 0xfa, 0x36, 0xa6, 0xd0}};
  static int taken;
  if (taken || !dev) return taken;
  IDXGIDevice *dx = NULL;
  IDXGIAdapter *ad = NULL;
  IDXGIFactory2 *fa = NULL;
  IDXGISwapChain1 *composed = NULL, *windowed = NULL;
  HWND h = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 16, 16, NULL, NULL, NULL, NULL);
  DXGI_SWAP_CHAIN_DESC1 sd = {0};
  sd.Width = sd.Height = 16;
  sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  sd.SampleDesc.Count = 1;
  sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  sd.BufferCount = 2;
  sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
  if (h && SUCCEEDED(ID3D11Device_QueryInterface(dev, &iid_device, (void **)&dx)) &&
      SUCCEEDED(IDXGIDevice_GetAdapter(dx, &ad)) && SUCCEEDED(IDXGIAdapter_GetParent(ad, &iid_factory2, (void **)&fa)) &&
      SUCCEEDED(IDXGIFactory2_CreateSwapChainForComposition(fa, (IUnknown *)dev, &sd, NULL, &composed)) &&
      SUCCEEDED(IDXGIFactory2_CreateSwapChainForHwnd(fa, (IUnknown *)dev, h, &sd, NULL, NULL, &windowed)))
    taken = sys_take_chain(0, composed) && sys_take_chain(1, windowed);
  if (windowed) IDXGISwapChain1_Release(windowed);
  if (composed) IDXGISwapChain1_Release(composed);
  if (fa) IDXGIFactory2_Release(fa);
  if (ad) IDXGIAdapter_Release(ad);
  if (dx) IDXGIDevice_Release(dx);
  if (h) DestroyWindow(h);
  return taken;
}

// A child window of the library's told nothing while quiet.
static LRESULT CALLBACK sys_quiet_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) { return DefWindowProcW(h, msg, wp, lp); }
static WNDPROC sys_quiet(HWND h) { return (WNDPROC)SetWindowLongPtrW(h, GWLP_WNDPROC, (LONG_PTR)sys_quiet_proc); }
static void sys_unquiet(HWND h, WNDPROC was) { SetWindowLongPtrW(h, GWLP_WNDPROC, (LONG_PTR)was); }

// The first frame of a surface past `sys_watch_from`: whether it came, and how often the system had told of its root
// restored and a slow timer had come due by then (since sys_watch).
static frames_fn sys_watch_frames;
static int sys_watch_wid, sys_watch_from, sys_watch_drew, sys_watch_events, sys_watch_timers;
static void sys_watch(frames_fn frames, int wid) {
  sys_watch_frames = frames;
  sys_watch_wid = wid;
  sys_watch_from = wid > 0 ? frames(wid) : 0;
  sys_watch_drew = sys_watch_events = sys_watch_timers = sys_events = sys_timers = 0;
}
static void sys_watch_look(void) {
  if (sys_watch_wid <= 0 || sys_watch_drew || sys_watch_frames(sys_watch_wid) <= sys_watch_from) return;
  sys_watch_drew = 1;
  sys_watch_events = sys_events;
  sys_watch_timers = sys_timers;
}

static int pump_dispatch_one(MSG *m) {
  if (m->message == WM_QUIT) {
    g_quit_seen = 1;
    PostQuitMessage((int)m->wParam);
    return 0;
  }
  if (m->message == WM_TIMER && m->hwnd && m->hwnd == sys_slow_h && m->wParam == sys_slow_id) sys_timers++;
  TranslateMessage(m);
  DispatchMessageW(m);
  sys_watch_look();
  return 1;
}

static void pump_ms(DWORD ms) {
  DWORD until = GetTickCount() + ms;
  MSG m;
  while ((LONG)(until - GetTickCount()) > 0) {
    while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
      if (!pump_dispatch_one(&m)) return;
    }
    Sleep(5);
  }
}

// Messages pumped till window `wid` has drawn a frame past `after` (frames counted by `frames`), `most` ms at most:
// its count then. A redraw asked while the window has its frame before still on the device waits for that one to be
// drawn (the host's frames in flight, win_flight.h), on a software rasterizer up to a frame's time (100-250 ms on the
// runner's WARP): the redraw must come, not within a fixed beat.
static int pump_until_frame(frames_fn frames, int wid, int after, DWORD most) {
  DWORD until = GetTickCount() + most;
  while ((LONG)(until - GetTickCount()) > 0 && !g_quit_seen) {
    pump_ms(10);
    if (frames(wid) > after) break;
  }
  return frames(wid);
}

// Each letter of `chars` typed into `child`: its key down, its character, its key up, sent; no message pumped between.
static void type_keys(HWND child, const char *chars) {
  for (int i = 0; chars[i]; i++) {
    WPARAM vk = (WPARAM)(chars[i] - 'a' + 'A');
    SendMessageW(child, WM_KEYDOWN, vk, 0);
    SendMessageW(child, WM_CHAR, (WPARAM)chars[i], 0);
    SendMessageW(child, WM_KEYUP, vk, 0);
  }
}

// Gate 5c's watch on a surface's child (subclassed): whether WM_CAPTURECHANGED came to it, and whether before its
// WM_DESTROY; with cap_watch_destroy_in_it, the host destroying the child from inside that WM_CAPTURECHANGED.
static WNDPROC cap_watch_prev;
static int cap_watch_changed, cap_watch_destroyed, cap_watch_changed_first, cap_watch_destroy_in_it;
static LRESULT CALLBACK cap_watch_wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == WM_CAPTURECHANGED && !cap_watch_changed) {
    cap_watch_changed = 1;
    cap_watch_changed_first = !cap_watch_destroyed;
    if (cap_watch_destroy_in_it) {
      DestroyWindow(h);
      return 0;
    }
  }
  if (msg == WM_DESTROY) cap_watch_destroyed = 1;
  return CallWindowProcW(cap_watch_prev, h, msg, wp, lp);
}

#define GATE22_QUIET_MS 300
static int g_gate22_pump_on_destroy = 0;
static int g_gate22_pump_fired = 0;
static int g_gate22_b_before_pump = -1;
static int g_gate22_b_after_pump = -1;
static int g_gate22_nested_wakes = 0;
static HWND g_gate22_nested_wake_hwnd = NULL;
static init_fn g_gate22_b_done_fn = NULL;

static void gate22_dummy_outside(int32_t kind, int32_t a, int32_t b) {
  (void)kind;
  (void)a;
  (void)b;
}

static LRESULT CALLBACK host_wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == WM_PARENTNOTIFY && LOWORD(wp) == WM_DESTROY && g_gate22_pump_on_destroy) {
    g_gate22_pump_on_destroy = 0;
    g_gate22_pump_fired = 1;
    g_gate22_b_before_pump = g_gate22_b_done_fn ? g_gate22_b_done_fn() : -1;
    MSG m;
    while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
      // the outside wake of an embedded host: WM_APP with wParam 1, posted to its message window
      if (m.message == WM_APP && m.wParam == 1) {
        g_gate22_nested_wakes++;
        g_gate22_nested_wake_hwnd = m.hwnd;
      }
      if (!pump_dispatch_one(&m)) break;
    }
    g_gate22_b_after_pump = g_gate22_b_done_fn ? g_gate22_b_done_fn() : -1;
    return 0;
  }
  return DefWindowProcW(h, msg, wp, lp);
}

static LRESULT CALLBACK red_host_wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == WM_ERASEBKGND) {
    RECT rc;
    GetClientRect(h, &rc);
    HBRUSH br = CreateSolidBrush(RGB(255, 0, 0));
    FillRect((HDC)wp, &rc, br);
    DeleteObject(br);
    return 1;
  }
  if (msg == WM_PAINT) {
    PAINTSTRUCT ps;
    HDC hdc = BeginPaint(h, &ps);
    HBRUSH br = CreateSolidBrush(RGB(255, 0, 0));
    FillRect(hdc, &ps.rcPaint, br);
    DeleteObject(br);
    EndPaint(h, &ps);
    return 0;
  }
  return DefWindowProcW(h, msg, wp, lp);
}

static int gate18_restore_noop(void *ctx) {
  (void)ctx;
  return 0;
}

static int gate18_restore_click_bits(void *ctx) {
  HWND h = (HWND)ctx;
  const LONG_PTR kClickBits = (LONG_PTR)(WS_EX_LAYERED | WS_EX_TRANSPARENT);
  LONG_PTR now = GetWindowLongPtrW(h, GWL_EXSTYLE);
  SetLastError(0);
  LONG_PTR prev = SetWindowLongPtrW(h, GWL_EXSTYLE, now | kClickBits);
  DWORD err = (prev == 0) ? GetLastError() : 0;
  BOOL swp = SetWindowPos(h, NULL, 0, 0, 0, 0,
                          SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
  LONG_PTR after = GetWindowLongPtrW(h, GWL_EXSTYLE);
  return (err == 0 && swp && (after & kClickBits) == kClickBits) ? 1 : 0;
}

static DWORD WINAPI gate17_prewarm_thread(LPVOID param) {
  typedef void (*prewarm_fn)(void);
  prewarm_fn fn = (prewarm_fn)param;
  if (fn) fn();
  return 0;
}

static void log_gate_ms(const char *name, DWORD *t0) {
  DWORD now = GetTickCount();
  printf("Gate %s elapsed=%lu ms\n", name, (unsigned long)(now - *t0));
  fflush(stdout);
  *t0 = now;
}

static HWND create_g9_window(const WNDCLASSEXW *wc, const wchar_t *title, int x, int y, int w, int h,
                             int no_activate) {
  DWORD ex = no_activate ? WS_EX_NOACTIVATE : 0;
  DWORD style = WS_OVERLAPPEDWINDOW | (no_activate ? 0 : WS_VISIBLE);
  HWND hw = CreateWindowExW(ex, wc->lpszClassName, title, style, x, y, w, h, NULL, NULL, wc->hInstance, NULL);
  if (hw && no_activate) ShowWindow(hw, SW_SHOWNOACTIVATE);
  return hw;
}

static int run_gate9_loop(const WNDCLASSEXW *wc, attach_fn guest_attach, detach_fn guest_detach, view_fn guest_view,
                          frames_fn guest_frames, poke_fn guest_poke, tick_fn guest_tick,
                          pump_fn guest_set_host_pump, set_presented_fn set_presented,
                          request_presented_fn request_presented, cancel_presented_fn cancel_presented,
                          frames_fn guest_motion_at, frames_fn guest_motion_first, frames_fn guest_motion_mids,
                          void *(*get_render_device)(void), int host_pump_start, int host_pump_end, int only_gate9_pump1, DWORD *gate_t0) {
  rc_detach = guest_detach;
  set_presented(rc_told);
  for (int host_pump = host_pump_start; host_pump < host_pump_end; host_pump++) {
    const char *clock = host_pump ? "host pump" : "own timer";
    guest_set_host_pump(host_pump);
    HWND winR = create_g9_window(wc, L"Host R", 120, 640, 320, 300, only_gate9_pump1);
    int widR = winR ? guest_attach((void *)winR, "Receipt-R", 0) : -1;
    if (widR <= 0) {
      fprintf(stderr, "FAIL: Gate 9 (%s) attach failed\n", clock);
      return 1;
    }
#define R_PUMP(ms)                                                 \
  do {                                                             \
    DWORD r_until = GetTickCount() + (ms);                         \
    while ((LONG)(r_until - GetTickCount()) > 0 && !g_quit_seen) { \
      if (host_pump) {                                             \
        rc_in_call = 1;                                            \
        guest_tick();                                              \
        rc_in_call = 0;                                            \
      }                                                            \
      pump_ms(16);                                                 \
    }                                                              \
  } while (0)
#define R_UNTIL(cond, ms)                                                                \
  do {                                                                                   \
    DWORD r_until2 = GetTickCount() + (ms);                                              \
    while (!(cond) && (LONG)(r_until2 - GetTickCount()) > 0 && !g_quit_seen) R_PUMP(16); \
  } while (0)
#define R_FAIL(...)               \
  do {                            \
    fprintf(stderr, __VA_ARGS__); \
    return 1;                     \
  } while (0)
    R_UNTIL(guest_frames(widR) > 0, 3000);
    R_PUMP(300);
    if (guest_frames(widR) <= 0) R_FAIL("FAIL: Gate 9 (%s) surface R drew no frame\n", clock);
    // (1)
    rc_n = 0;
    rc_in_call = 1;
    uint64_t t1 = request_presented(widR);
    rc_in_call = 0;
    int f0 = guest_frames(widR);
    R_UNTIL(rc_n > 0, 3000);
    int f1 = guest_frames(widR);
    R_PUMP(300);
    if (t1 == 0 || request_presented(0) != 0 || rc_n != 1 || rc_count(widR, t1) != 1 || f1 <= f0 ||
        guest_frames(widR) - f1 > 1)
      R_FAIL("FAIL: Gate 9(1) %s — at rest: ticket %llu told %d of %d, frames %d -> %d -> %d\n", clock,
             (unsigned long long)t1, rc_count(widR, t1), rc_n, f0, f1, guest_frames(widR));
    // (2)
    rc_n = 0;
    uint64_t t2 = request_presented(widR);
    cancel_presented(widR, t2);
    R_PUMP(250);
    uint64_t t3a = request_presented(widR);
    cancel_presented(widR, t3a);
    uint64_t t3b = request_presented(widR);
    R_UNTIL(rc_n > 0, 3000);
    R_PUMP(150);
    if (rc_n != 1 || rc_count(widR, t3b) != 1 || t2 == 0 || t3a == 0)
      R_FAIL("FAIL: Gate 9(2) %s — withdrawn / asked again: told %d, new ticket told %d\n", clock, rc_n,
             rc_count(widR, t3b));
    // (3), (3b), (3c): run all four hidden-state observations concurrently across winR (minimized) and
    // three non-overlapping child containers in a separate visible host window (winH), preserving each
    // case's full 150 ms settle + 300 ms ask window + 600 ms retry-quiet window (two or three 250 ms
    // retries where nothing may be drawn) in one 1200 ms wait instead of four sequential ones.
    {
      HWND winH = create_g9_window(wc, L"Host H", 380, 60, 340, 260, only_gate9_pump1);
      HWND boxB = winH ? CreateWindowExW(0, wc->lpszClassName, L"", WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN, 0, 0,
                                         100, 200, winH, NULL, wc->hInstance, NULL)
                       : NULL;
      HWND boxC = winH ? CreateWindowExW(0, wc->lpszClassName, L"", WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN, 100, 0,
                                         100, 200, winH, NULL, wc->hInstance, NULL)
                       : NULL;
      HWND boxK = winH ? CreateWindowExW(0, wc->lpszClassName, L"", WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN, 200, 0,
                                         100, 200, winH, NULL, wc->hInstance, NULL)
                       : NULL;
      int widB9 = boxB ? guest_attach((void *)boxB, "Receipt-B", 0) : -1;
      int widC9 = boxC ? guest_attach((void *)boxC, "Receipt-C", 0) : -1;
      int widK = boxK ? guest_attach((void *)boxK, "Receipt-K", 0) : -1;
      HWND winM = create_g9_window(wc, L"Host M", 760, 60, 200, 200, only_gate9_pump1);
      int widM = winM ? guest_attach((void *)winM, "Receipt-M", 0) : -1;
      R_UNTIL(widB9 > 0 && guest_frames(widB9) > 0 && widC9 > 0 && guest_frames(widC9) > 0 && widK > 0 &&
                  guest_frames(widK) > 0 && widM > 0 && guest_frames(widM) > 0,
              3000);
      if (widB9 <= 0 || guest_frames(widB9) <= 0 || widC9 <= 0 || guest_frames(widC9) <= 0 || widK <= 0 ||
          guest_frames(widK) <= 0 || widM <= 0 || guest_frames(widM) <= 0)
        R_FAIL("FAIL: Gate 9(3b/3c/3d) %s — hidden-state surfaces not attached or drew nothing (B=%d C=%d K=%d "
               "M=%d)\n", clock, widB9, widC9, widK, widM);
      HWND childB9 = (HWND)guest_view(widB9);
      HWND childK = (HWND)guest_view(widK);
      if (!childB9 || !childK)
        R_FAIL("FAIL: Gate 9(3b/3c) %s — missing child HWND (childB9=%p childK=%p)\n", clock, (void *)childB9,
               (void *)childK);

      R_PUMP(100);
      rc_n = 0;
      // (3d) M's receipt frame drawn, its Present refused (the device said busy), then its window minimized
      if (!sys_take_presents((ID3D11Device *)get_render_device()))
        R_FAIL("FAIL: Gate 9(3d) %s — DXGI's Present not taken\n", clock);
      int fd0 = guest_frames(widM);
      sys_make_busy(guest_frames, widM);
      uint64_t td = request_presented(widM);
      R_UNTIL(sys_refused > 0, 3000);
      int refused_drawn = guest_frames(widM) - fd0;
      double hid_at = now_ms();
      if (td == 0 || refused_drawn < 1 || sys_refused < 1 || rc_n != 0) {
        rc_list(hid_at, hid_at);
        R_FAIL("FAIL: Gate 9(3d) %s — M (wid=%d ticket=%llu) before its window is minimized: %d drawn, %d refused, %d "
               "told (want some, some, 0)\n",
               clock, widM, (unsigned long long)td, refused_drawn, sys_refused, rc_n);
      }
      ShowWindow(winM, SW_MINIMIZE);
      ShowWindow(winR, SW_MINIMIZE);
      ShowWindow(childB9, SW_HIDE);
      ShowWindow(boxC, SW_HIDE);
      HWND coverC = CreateWindowExW(0, wc->lpszClassName, L"", WS_CHILD | WS_VISIBLE, 100, 0, 100, 200, winH, NULL,
                                    wc->hInstance, NULL);
      if (!coverC) R_FAIL("FAIL: Gate 9(3c) %s — coverC CreateWindowExW failed\n", clock);
      SetWindowPos(childK, NULL, 0, 0, 0, 0,
                   SWP_HIDEWINDOW | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
      R_PUMP(150);
      int fm0 = guest_frames(widR), fb0 = guest_frames(widB9), fc0 = guest_frames(widC9), fk0 = guest_frames(widK);
      fd0 = guest_frames(widM);
      uint64_t tm = request_presented(widR);
      uint64_t th = request_presented(widB9);
      uint64_t tc = request_presented(widC9);
      uint64_t tk = request_presented(widK);
      // (the asked frame and what the app's frame asks after it, done by 300 ms; then 600 ms, two or three of the
      // receipt's 250 ms retries, in which nothing may be drawn: the retry only asks)
      R_PUMP(300);
      int fm1 = guest_frames(widR), fb1 = guest_frames(widB9), fc1 = guest_frames(widC9), fk1 = guest_frames(widK);
      int fd1 = guest_frames(widM);
      // (the device done with it: nothing drawn for that either)
      sys_busy = 0;
      double free_at = now_ms();
      R_PUMP(600);
      int drawn_min = guest_frames(widR) - fm1;
      int drawn_hid = guest_frames(widB9) - fb1;
      int drawn_c = guest_frames(widC9) - fc1;
      int drawn_k = guest_frames(widK) - fk1;
      int drawn_busy = guest_frames(widM) - fd1;
      int told_while_hidden = rc_n;
      printf("Gate 9(3) %s: root minimized, %d frame(s) in the first 300 ms, %d in the 600 ms after\n", clock,
             fm1 - fm0, drawn_min);
      printf("Gate 9(3b) %s: child hidden, %d frame(s) in the first 300 ms, %d in the 600 ms after\n", clock,
             fb1 - fb0, drawn_hid);
      printf("Gate 9(3c) %s: container hidden, %d frame(s) in the first 300 ms, %d in the 600 ms after\n", clock,
             fc1 - fc0, drawn_c);
      printf("Gate 9(3c) %s: SetWindowPos hidden, %d frame(s) in the first 300 ms, %d in the 600 ms after\n", clock,
             fk1 - fk0, drawn_k);
      printf("Gate 9(3d) %s: present refused, then root minimized, %d frame(s) in the first 300 ms, %d in the 600 ms "
             "after\n", clock, fd1 - fd0, drawn_busy);
      ShowWindow(winR, only_gate9_pump1 ? SW_SHOWNOACTIVATE : SW_RESTORE);
      ShowWindow(winM, only_gate9_pump1 ? SW_SHOWNOACTIVATE : SW_RESTORE);
      ShowWindow(childB9, SW_SHOW);
      DestroyWindow(coverC);
      ShowWindow(boxC, SW_SHOW);
      SetWindowPos(childK, NULL, 0, 0, 0, 0,
                   SWP_SHOWWINDOW | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
      R_UNTIL(rc_n >= 5, 3000);
      R_PUMP(150);
      if (tm == 0 || th == 0 || tc == 0 || tk == 0 || told_while_hidden != 0 || drawn_min != 0 || drawn_hid != 0 ||
          drawn_c != 0 || drawn_k != 0 || rc_n != 5 || rc_count(widR, tm) != 1 || rc_count(widB9, th) != 1 ||
          rc_count(widC9, tc) != 1 || rc_count(widK, tk) != 1) {
        rc_list(hid_at, free_at);
        R_FAIL("FAIL: Gate 9(3/3b/3c) %s — told while hidden %d (want 0), drawn min=%d hid=%d cont=%d swp=%d "
               "(want 0), after restore told %d (want 5), tickets R=%d B=%d C=%d K=%d M=%d (want 1 each; wids %d %d %d "
               "%d %d)\n",
               clock, told_while_hidden, drawn_min, drawn_hid, drawn_c, drawn_k, rc_n, rc_count(widR, tm),
               rc_count(widB9, th), rc_count(widC9, tc), rc_count(widK, tk), rc_count(widM, td), widR, widB9, widC9,
               widK, widM);
      }
      if (fd1 != fd0 || drawn_busy != 0 || rc_count(widM, td) != 1) {
        rc_list(hid_at, free_at);
        R_FAIL("FAIL: Gate 9(3d) %s — present refused, then root minimized: %d and %d drawn while minimized (want 0, "
               "0), told %d once restored (want 1)\n",
               clock, fd1 - fd0, drawn_busy, rc_count(widM, td));
      }
      guest_detach(widM);
      DestroyWindow(winM);
      guest_detach(widK);
      guest_detach(widC9);
      guest_detach(widB9);
      DestroyWindow(winH);
    }
    // (3e)
    {
      HWND winN = create_g9_window(wc, L"Host N", 760, 300, 300, 200, only_gate9_pump1);
      int widN = winN ? guest_attach((void *)winN, "Motion", 0) : -1;
      R_UNTIL(widN > 0 && guest_frames(widN) > 0, 3000);
      if (widN <= 0 || guest_frames(widN) <= 0)
        R_FAIL("FAIL: Gate 9(3e) %s — surface N not attached or drew nothing (wid %d)\n", clock, widN);
      // What may say that N is back, one at a time: nothing (then, 1500 ms on, a message of its own), the system's
      // event, a look a second on. Each tick looks too, so a host that drives them itself needs none of these: there,
      // nothing said, only that it goes on.
      static const char *const by[] = {"nothing", "the event", "the look"};
      HWND childN = (HWND)guest_view(widN), childR = (HWND)guest_view(widR);
      WNDPROC procN = sys_quiet(childN), procR = sys_quiet(childR);
      sys_event_root = winN;
      for (int k = 0; k < (host_pump ? 1 : 3); k++) {
        sys_event_mute = k != 1;
        sys_mute_timers(k != 2);
        R_PUMP(100);
        ShowWindow(winN, SW_MINIMIZE);
        R_PUMP(150);
        int fn0 = guest_frames(widN), mids0 = guest_motion_mids(widN);
        guest_poke(widN);
        R_PUMP(500);
        int fn1 = guest_frames(widN), unsaid = 0;
        sys_watch(guest_frames, widN);
        ShowWindow(winN, only_gate9_pump1 ? SW_SHOWNOACTIVATE : SW_RESTORE);
        DWORD restored = GetTickCount();
        if (!host_pump && k == 0) {
          R_PUMP(1500);
          unsaid = guest_frames(widN) - fn1;
          sys_unquiet(childN, procN);
          InvalidateRect(childN, NULL, FALSE);
        }
        R_UNTIL(guest_frames(widN) > fn1, 3000);
        DWORD took = GetTickCount() - restored;
        int events = sys_watch_events, timers = sys_watch_timers;
        R_PUMP(100);
        if (!host_pump && k == 0) procN = sys_quiet(childN);
        int first = guest_motion_first(widN), at = guest_motion_at(widN), mids = guest_motion_mids(widN) - mids0;
        int want_at = 100 * (k + 1);
        int said = host_pump || (k == 0 ? unsaid == 0 && timers == 0 : k == 1 ? events > 0 && timers == 0 : timers > 0);
        printf("Gate 9(3e) %s: no receipt, restored, told by %s: %d drawn while minimized, %d with nothing said, a frame "
               "%lu ms after (%d event(s), %d look(s) before it), its motion first at %d px, then %d, %d times short\n",
               clock, by[k], fn1 - fn0, unsaid, (unsigned long)took, events, timers, first, at, mids);
        if (fn1 != fn0 || guest_frames(widN) <= fn1 || !said || first != want_at || at != want_at || mids != 0)
          R_FAIL("FAIL: Gate 9(3e) %s — no receipt, restored, told by %s: %d drawn while minimized (want 0), %d with "
                 "nothing said (want 0), %d after (want some), %d event(s) and %d look(s) before it, its motion first at "
                 "%d px, then %d, %d times short of it (want %d, %d, 0)\n", clock, by[k], fn1 - fn0, unsaid,
                 guest_frames(widN) - fn1, events, timers, first, at, mids, want_at, want_at);
      }
      sys_watch(guest_frames, 0);
      sys_event_root = NULL;
      sys_event_mute = 0;
      sys_mute_timers(0);
      sys_unquiet(childN, procN);
      sys_unquiet(childR, procR);
      guest_detach(widN);
      DestroyWindow(winN);
    }
    // (4)
    rc_n = 0;
    uint64_t t5 = request_presented(widR);
    for (int k = 0; k < 12; k++) {
      guest_poke(widR);
      R_PUMP(16);
    }
    R_UNTIL(rc_n > 0, 3000);
    R_PUMP(150);
    if (rc_n != 1 || rc_count(widR, t5) != 1)
      R_FAIL("FAIL: Gate 9(4) %s — continuous changes: told %d, its ticket %d (want 1, 1)\n", clock, rc_n,
             rc_count(widR, t5));
    // (5)
    HWND winS = create_g9_window(wc, L"Host S", 460, 640, 320, 300, only_gate9_pump1);
    int widS = winS ? guest_attach((void *)winS, "Receipt-S", 0) : -1;
    R_UNTIL(widS > 0 && guest_frames(widS) > 0, 3000);
    if (widS <= 0 || widS == widR || guest_frames(widS) <= 0)
      R_FAIL("FAIL: Gate 9(5) %s — surface S not attached or drew nothing (wid %d)\n", clock, widS);
    rc_n = 0;
    uint64_t tS = request_presented(widS);
    uint64_t tR = request_presented(widR);
    rc_detach_wid = widS;
    R_UNTIL(rc_n >= 2, 3000);
    R_PUMP(200);
    if (tS == 0 || tR == 0 || tS == tR || rc_n != 2 || rc_count(widS, tS) != 1 || rc_count(widR, tR) != 1 ||
        rc_detach_wid != 0 || request_presented(widS) != 0)
      R_FAIL("FAIL: Gate 9(5) %s — two surfaces: told %d, S's %d, R's %d (want 2, 1, 1), S detached in its "
             "receipt %d\n", clock, rc_n, rc_count(widS, tS), rc_count(widR, tR), rc_detach_wid == 0);
    // (6)
    int widF = guest_attach((void *)winS, "Receipt-F", 0);
    R_UNTIL(widF > 0 && guest_frames(widF) > 0, 3000);
    if (widF <= 0 || guest_frames(widF) <= 0)
      R_FAIL("FAIL: Gate 9(6) %s — surface F not attached or drew nothing (wid %d)\n", clock, widF);
    rc_n = 0;
    uint64_t tF = request_presented(widF);
    rc_in_call = 1;
    guest_detach(widF);
    int widG = guest_attach((void *)winS, "Receipt-G", 0);
    rc_in_call = 0;
    R_UNTIL(widG > 0 && guest_frames(widG) > 0, 3000);
    R_PUMP(250);
    if (tF == 0 || widG != widF || guest_frames(widG) <= 0 || rc_n != 0)
      R_FAIL("FAIL: Gate 9(6) %s — ticket %llu of detached wid %d: given to %d (want the same), G drew %d, told %d "
             "(want 0)\n", clock, (unsigned long long)tF, widF, widG, guest_frames(widG), rc_n);
    uint64_t tG = request_presented(widG);
    R_UNTIL(rc_n > 0, 3000);
    R_PUMP(200);
    if (tG == 0 || tG == tF || rc_n != 1 || rc_count(widG, tG) != 1 || rc_count(widF, tF) != 0)
      R_FAIL("FAIL: Gate 9(6) %s — G's own ticket: told %d, G's %d, F's old %d (want 1, 1, 0)\n", clock, rc_n,
             rc_count(widG, tG), rc_count(widF, tF));
    // (7)
    HWND winX = create_g9_window(wc, L"Host X", 800, 640, 320, 300, only_gate9_pump1);
    int widX = winX ? guest_attach((void *)winX, "Receipt-X", 0) : -1;
    R_UNTIL(widX > 0 && guest_frames(widX) > 0, 3000);
    if (widX <= 0 || guest_frames(widX) <= 0)
      R_FAIL("FAIL: Gate 9(7) %s — surface X not attached or drew nothing (wid %d)\n", clock, widX);
    rc_n = 0;
    uint64_t tX = request_presented(widX);
    DestroyWindow(winX);
    R_PUMP(250);
    int widY = guest_attach((void *)winS, "Receipt-Y", 0);
    R_UNTIL(widY > 0 && guest_frames(widY) > 0, 3000);
    uint64_t tY = widY > 0 ? request_presented(widY) : 0;
    R_UNTIL(rc_n > 0, 3000);
    R_PUMP(200);
    if (tX == 0 || widY <= 0 || tY == 0 || rc_count(widX, tX) != 0 || rc_n != 1 || rc_count(widY, tY) != 1)
      R_FAIL("FAIL: Gate 9(7) %s — host window closed under a ticket: X's %d (want 0); Y (wid %d, X was %d) told %d, "
             "its own %d (want 1, 1)\n", clock, rc_count(widX, tX), widY, widX, rc_n, rc_count(widY, tY));
    guest_detach(widY);
    guest_detach(widG);
    guest_detach(widR);
    DestroyWindow(winS);
    DestroyWindow(winR);
    pump_ms(60);
#undef R_FAIL
#undef R_UNTIL
#undef R_PUMP
  }
  guest_set_host_pump(0);
  if (rc_told_in_call != 0) {
    fprintf(stderr, "FAIL: Gate 9 — %d receipt(s) told inside a call into the library\n", rc_told_in_call);
    return 1;
  }
  set_presented(NULL);
  if (only_gate9_pump1) {
    if (g_quit_seen) {
      fprintf(stderr, "FAIL: Gate 9 (host pump) — saw unexpected WM_QUIT!\n");
      return 1;
    }
    printf("Gate 9 (host pump) receipts ok\n");
    log_gate_ms("9 (host pump)", gate_t0);
    fflush(stdout);
    return 0;
  }
  if (host_pump_end == 1) {
    printf("Gate 9 (own timer) receipts ok\n");
  } else {
    printf("Gate 9 receipts ok (own timer and host pump)\n");
  }
  return 0;
}

// Window `h` in front, where the system sends the keys: refused to a program that had no input last, so an empty mouse
// input first.
static int to_front(HWND h) {
  for (DWORD t0 = GetTickCount(); GetForegroundWindow() != h && GetTickCount() - t0 < 10000;) {
    INPUT none = {0};
    none.type = INPUT_MOUSE;
    SendInput(1, &none, sizeof none);
    SetForegroundWindow(h);
    pump_ms(20);
  }
  return GetForegroundWindow() == h;
}

// What a surface's preparing told (win.h mb_embed_prepare_show), in order; and what is on the screen where a window is
// about to be, a picture every ms or so on a thread of its own: at three points of it (its page twice, the second where
// a page still of a smaller size has nothing; its own ground), the host's red left out, anything else but what is to be.
typedef void (*prepared_fn)(int32_t wid, uint64_t ticket, int32_t how);
typedef void (*set_prepared_fn)(prepared_fn fn);
typedef uint64_t (*prepare_show_fn)(int32_t wid);
typedef void (*cancel_prepare_fn)(int32_t wid, uint64_t ticket);
enum { PR_READY = 1, PR_TIMED_OUT, PR_CANCELLED, PR_DETACHED, PR_LAPSED, PR_MAX = 256 };
static struct { int32_t wid, how; uint64_t ticket; } pr_told[PR_MAX];
static int pr_n;
static void pr_on(int32_t wid, uint64_t ticket, int32_t how) {
  if (pr_n < PR_MAX) pr_told[pr_n].wid = wid, pr_told[pr_n].ticket = ticket, pr_told[pr_n].how = how, pr_n++;
}
// How often ticket `t` was told `how` (0: anything).
static int pr_count(uint64_t t, int how) {
  int n = 0;
  for (int i = 0; i < pr_n; i++) n += pr_told[i].ticket == t && (!how || pr_told[i].how == how);
  return n;
}
static int pr_wait(uint64_t t, int how, DWORD most) {
  DWORD until = GetTickCount() + most;
  while ((LONG)(until - GetTickCount()) > 0 && !g_quit_seen && !pr_count(t, how)) pump_ms(1);
  return pr_count(t, how) == 1;
}
#define G24_X 700
#define G24_Y 60
#define G24_W 320
#define G24_H 400
static volatile LONG seen_stop, seen_n;
static int seen_page, seen_other;  // pictures with the page wholly there, and with neither it nor the host's red
static int seen_ground;  // of the latter, those of the surface's window's own ground (win_app.c WM_ERASEBKGND)
static COLORREF seen_want, seen_first_other;
static int seen_near(COLORREF c, COLORREF w) {
  return abs(GetRValue(c) - GetRValue(w)) < 12 && abs(GetGValue(c) - GetGValue(w)) < 12 &&
         abs(GetBValue(c) - GetBValue(w)) < 12;
}
static DWORD WINAPI seen_run(LPVOID arg) {
  (void)arg;
  static const POINT at[3] = {{160, 300}, {300, 380}, {300, 12}};
  HDC sc = GetDC(NULL), mem = CreateCompatibleDC(sc);
  BITMAPINFO bi;
  ZeroMemory(&bi, sizeof bi);
  bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bi.bmiHeader.biWidth = G24_W, bi.bmiHeader.biHeight = -G24_H, bi.bmiHeader.biPlanes = 1, bi.bmiHeader.biBitCount = 32;
  unsigned char *bits = NULL;
  HBITMAP dib = CreateDIBSection(mem, &bi, DIB_RGB_COLORS, (void **)&bits, NULL, 0);
  HGDIOBJ was = SelectObject(mem, dib);
  while (!seen_stop) {
    BitBlt(mem, 0, 0, G24_W, G24_H, sc, G24_X, G24_Y, SRCCOPY);
    GdiFlush();
    int right = 0;
    for (int i = 0; i < 3; i++) {
      const unsigned char *q = bits + (at[i].y * G24_W + at[i].x) * 4;
      COLORREF c = RGB(q[2], q[1], q[0]);
      if (seen_near(c, i == 2 ? RGB(16, 16, 16) : seen_want)) {
        right++;
      } else if (!seen_near(c, RGB(255, 0, 0))) {
        if (!seen_other) seen_first_other = c;
        seen_other++;
        seen_ground += seen_near(c, RGB(245, 245, 247));
      }
    }
    seen_page += right == 3;
    InterlockedIncrement(&seen_n);
    Sleep(1);
  }
  SelectObject(mem, was);
  DeleteObject(dib);
  DeleteDC(mem);
  ReleaseDC(NULL, sc);
  return 0;
}
// `top` shown, seen from before it for `ms` after: 1 where nothing but the host's red, then the page in `want` and the
// surface's ground, was ever there. How long ShowWindow took in *took.
static int seen_shown(HWND top, COLORREF want, DWORD ms, double *took) {
  seen_stop = seen_n = 0;
  seen_page = seen_other = seen_ground = 0;
  seen_want = want;
  HANDLE th = CreateThread(NULL, 0, seen_run, NULL, 0, NULL);
  if (!th) return 0;
  while (seen_n < 1) Sleep(1);
  double from = now_ms();
  ShowWindow(top, SW_SHOWNA);
  *took = now_ms() - from;
  pump_ms(ms);
  seen_stop = 1;
  WaitForSingleObject(th, INFINITE);
  CloseHandle(th);
  return seen_page > 0 && seen_other == 0;
}

int main(int argc, const char **argv) {
  DWORD gate_t0 = GetTickCount();
  int skip_gate9_pump1 = 0;
  int only_gate9_pump1 = 0;
  if (argc < 2 || argc > 3) {
    fprintf(stderr, "Usage: %s <path/to/embed_guest.dll> [--skip-gate9-pump1|--only-gate9-pump1]\n", argv[0]);
    return 2;
  }
  if (argc == 3) {
    if (strcmp(argv[2], "--skip-gate9-pump1") == 0) {
      skip_gate9_pump1 = 1;
    } else if (strcmp(argv[2], "--only-gate9-pump1") == 0) {
      only_gate9_pump1 = 1;
    } else {
      fprintf(stderr, "Usage: %s <path/to/embed_guest.dll> [--skip-gate9-pump1|--only-gate9-pump1]\n", argv[0]);
      return 2;
    }
  }

  HMODULE lib = LoadLibraryA(argv[1]);
  if (!lib) {
    fprintf(stderr, "FAIL: LoadLibraryA(%s) err=%lu\n", argv[1], (unsigned long)GetLastError());
    return 1;
  }

  init_fn guest_init = (init_fn)GetProcAddress(lib, "guest_embed_init");
  attach_fn guest_attach = (attach_fn)GetProcAddress(lib, "guest_embed_attach");
  detach_fn guest_detach = (detach_fn)GetProcAddress(lib, "guest_embed_detach");
  view_fn guest_view = (view_fn)GetProcAddress(lib, "guest_embed_view");
  frames_fn guest_frames = (frames_fn)GetProcAddress(lib, "guest_embed_frames");
  has_str_fn guest_has_ime = (has_str_fn)GetProcAddress(lib, "guest_embed_has_ime_text");
  has_str_fn guest_has_submit = (has_str_fn)GetProcAddress(lib, "guest_embed_has_submitted_text");
  has_str_fn guest_has_label = (has_str_fn)GetProcAddress(lib, "guest_embed_has_label");
  frames_fn guest_btn_pressed = (frames_fn)GetProcAddress(lib, "guest_embed_btn_pressed");
  frames_fn guest_btn_clicks = (frames_fn)GetProcAddress(lib, "guest_embed_btn_clicks");
  frames_fn guest_btn_cx = (frames_fn)GetProcAddress(lib, "guest_embed_btn_center_x");
  frames_fn guest_btn_cy = (frames_fn)GetProcAddress(lib, "guest_embed_btn_center_y");
  frames_fn guest_motion_at = (frames_fn)GetProcAddress(lib, "guest_embed_motion_at");
  frames_fn guest_motion_first = (frames_fn)GetProcAddress(lib, "guest_embed_motion_first");
  frames_fn guest_motion_mids = (frames_fn)GetProcAddress(lib, "guest_embed_motion_mids");
  focus_fn guest_focus = (focus_fn)GetProcAddress(lib, "guest_embed_focus");
  poke_fn guest_poke = (poke_fn)GetProcAddress(lib, "guest_embed_poke");
  frames_fn guest_composed = (frames_fn)GetProcAddress(lib, "guest_embed_composed");
  typedef int (*env_match_fn)(const char *name, const char *expected);
  env_match_fn guest_env_matches = (env_match_fn)GetProcAddress(lib, "guest_embed_env_matches");
  init_fn guest_app_visible = (init_fn)GetProcAddress(lib, "guest_embed_app_visible");
  tick_fn guest_tick = (tick_fn)GetProcAddress(lib, "guest_embed_tick");
  pump_fn guest_set_host_pump = (pump_fn)GetProcAddress(lib, "guest_embed_set_host_pump");
  set_presented_fn set_presented = (set_presented_fn)GetProcAddress(lib, "mb_embed_set_presented_callback");
  request_presented_fn request_presented = (request_presented_fn)GetProcAddress(lib, "mb_embed_request_presented");
  cancel_presented_fn cancel_presented = (cancel_presented_fn)GetProcAddress(lib, "mb_embed_cancel_presented");
  present_now_fn present_now = (present_now_fn)GetProcAddress(lib, "mb_embed_present_now");
  present_now_ex_fn present_now_ex = (present_now_ex_fn)GetProcAddress(lib, "mb_embed_present_now_ex");
  clear_visual_fn clear_visual = (clear_visual_fn)GetProcAddress(lib, "mb_embed_clear_visual");
  set_bounds_fn set_bounds = (set_bounds_fn)GetProcAddress(lib, "mb_embed_set_bounds");
  set_root_cloaked_fn set_root_cloaked = (set_root_cloaked_fn)GetProcAddress(lib, "mb_embed_set_root_cloaked");
  attach_tex_mode_fn guest_attach_tex_mode = (attach_tex_mode_fn)GetProcAddress(lib, "guest_embed_attach_texture_mode");
  init_fn guest_effect_caps = (init_fn)GetProcAddress(lib, "guest_embed_effect_caps");
  frames_fn guest_effect_active = (frames_fn)GetProcAddress(lib, "guest_embed_effect_active");
  set_mode_fn guest_effect_read_center = (set_mode_fn)GetProcAddress(lib, "guest_embed_effect_read_center_px");
  set_mode_fn guest_warp_set_mode = (set_mode_fn)GetProcAddress(lib, "guest_embed_warp_set_mode");
  frames_fn guest_warp_ok = (frames_fn)GetProcAddress(lib, "guest_embed_warp_ok");
  frames_fn guest_warp_src_drawn = (frames_fn)GetProcAddress(lib, "guest_embed_warp_src_drawn");
  read_px_fn guest_warp_read_px = (read_px_fn)GetProcAddress(lib, "guest_embed_warp_read_px");
  frames_fn guest_cross_status = (frames_fn)GetProcAddress(lib, "guest_embed_cross_status");
  init_fn guest_gpu3d_caps = (init_fn)GetProcAddress(lib, "guest_embed_gpu3d_caps");
  frames_fn guest_gpu3d_status = (frames_fn)GetProcAddress(lib, "guest_embed_gpu3d_status");
  read_3d_px_fn guest_gpu3d_read_px = (read_3d_px_fn)GetProcAddress(lib, "guest_embed_gpu3d_read_px");
  set_capture_owner_fn guest_set_capture_owner = (set_capture_owner_fn)GetProcAddress(lib, "guest_embed_set_capture_owner");
  typedef void (*capture_prewarm_fn)(void);
  capture_prewarm_fn host_cap_prewarm = (capture_prewarm_fn)GetProcAddress(lib, "mb_host_display_capture_stream_prewarm");
  tick_fn guest_cap_reset = (tick_fn)GetProcAddress(lib, "guest_embed_capture_reset_counters");
  frames_fn guest_cap_start = (frames_fn)GetProcAddress(lib, "guest_embed_capture_start");
  detach_fn guest_cap_stop = (detach_fn)GetProcAddress(lib, "guest_embed_capture_stop");
  init_fn guest_cap_ok_frames = (init_fn)GetProcAddress(lib, "guest_embed_capture_ok_frames");
  init_fn guest_cap_last_w = (init_fn)GetProcAddress(lib, "guest_embed_capture_last_w");
  init_fn guest_cap_last_h = (init_fn)GetProcAddress(lib, "guest_embed_capture_last_h");
  init_fn guest_cap_end_count = (init_fn)GetProcAddress(lib, "guest_embed_capture_end_count");
  init_fn guest_cap_last_end_id = (init_fn)GetProcAddress(lib, "guest_embed_capture_last_end_id");
  read_px_fn guest_cap_read_px = (read_px_fn)GetProcAddress(lib, "guest_embed_capture_read_px");
  typedef int (*cap_warp_set_fn)(int dst_wid, int cap_wid, int mode);
  cap_warp_set_fn guest_cap_warp_set = (cap_warp_set_fn)GetProcAddress(lib, "guest_embed_cap_warp_set");
  read_px_fn guest_effect_read_px = (read_px_fn)GetProcAddress(lib, "guest_embed_effect_read_px");
  typedef int32_t (*import_offer_fn)(uint32_t frame, void *nt_handle);
  typedef void (*import_revoke_fn)(uint32_t frame);
  typedef void *(*render_device_fn)(void);
  typedef double (*graves_in_fn)(double beat_ms);
  typedef void (*outside_cb_fn)(int32_t kind, int32_t a, int32_t b);
  typedef int32_t (*host_set_outside_fn)(outside_cb_fn fn);
  typedef int (*import_start_fn)(int wid, int frame, int w, int h);
  typedef int (*import_loop_start_fn)(int wid, int frame_a, int frame_b, int w, int h);
  typedef int (*import_global_start_fn)(int frame, int w, int h);
  import_offer_fn import_offer = (import_offer_fn)GetProcAddress(lib, "mb_embed_import_offer");
  import_revoke_fn import_revoke = (import_revoke_fn)GetProcAddress(lib, "mb_embed_import_revoke");
  render_device_fn get_render_device = (render_device_fn)GetProcAddress(lib, "mb_render_device");
  graves_in_fn graves_in = (graves_in_fn)GetProcAddress(lib, "mb_render_graves_ask_in_ms");
  host_set_outside_fn host_set_outside = (host_set_outside_fn)GetProcAddress(lib, "mb_host_set_outside");
  import_start_fn guest_import_start = (import_start_fn)GetProcAddress(lib, "guest_embed_import_start");
  import_loop_start_fn guest_import_loop_start = (import_loop_start_fn)GetProcAddress(lib, "guest_embed_import_loop_start");
  import_global_start_fn guest_import_global_start = (import_global_start_fn)GetProcAddress(lib, "guest_embed_import_global_start");
  tick_fn guest_import_cleanup = (tick_fn)GetProcAddress(lib, "guest_embed_import_cleanup");
  init_fn guest_import_a_done = (init_fn)GetProcAddress(lib, "guest_embed_import_a_done");
  init_fn guest_import_a_ok = (init_fn)GetProcAddress(lib, "guest_embed_import_a_ok");
  init_fn guest_import_a_early = (init_fn)GetProcAddress(lib, "guest_embed_import_a_early");
  init_fn guest_import_b_accepted = (init_fn)GetProcAddress(lib, "guest_embed_import_b_accepted");
  init_fn guest_import_b_done = (init_fn)GetProcAddress(lib, "guest_embed_import_b_done");
  init_fn guest_import_b_ok = (init_fn)GetProcAddress(lib, "guest_embed_import_b_ok");
  init_fn guest_import_b_wid = (init_fn)GetProcAddress(lib, "guest_embed_import_b_wid");
  init_fn guest_import_post_frames = (init_fn)GetProcAddress(lib, "guest_embed_import_loop_post_frames");
  init_fn guest_import_live_surfaces = (init_fn)GetProcAddress(lib, "guest_embed_import_live_surfaces");
  init_fn guest_import_supported = (init_fn)GetProcAddress(lib, "guest_embed_import_supported");
  if (!guest_tick || !guest_set_host_pump || !set_presented || !request_presented || !cancel_presented || !present_now ||
      !present_now_ex || !clear_visual || !set_bounds || !set_root_cloaked || !guest_attach_tex_mode ||
      !guest_effect_caps || !guest_effect_active || !guest_effect_read_center || !guest_warp_set_mode || !guest_warp_ok ||
      !guest_warp_src_drawn || !guest_warp_read_px || !guest_cross_status || !guest_gpu3d_caps || !guest_gpu3d_status ||
      !guest_gpu3d_read_px ||
      !guest_set_capture_owner || !host_cap_prewarm || !guest_cap_reset || !guest_cap_start || !guest_cap_stop ||
      !guest_cap_ok_frames || !guest_cap_last_w || !guest_cap_last_h || !guest_cap_end_count || !guest_cap_last_end_id ||
      !guest_cap_read_px || !guest_cap_warp_set || !guest_effect_read_px ||
      !import_offer || !import_revoke || !get_render_device || !graves_in || !host_set_outside ||
      !guest_import_start || !guest_import_loop_start || !guest_import_global_start || !guest_import_cleanup ||
      !guest_import_a_done || !guest_import_a_ok || !guest_import_a_early || !guest_import_b_accepted ||
      !guest_import_b_done || !guest_import_b_ok || !guest_import_b_wid || !guest_import_post_frames ||
      !guest_import_live_surfaces || !guest_import_supported) {
    fprintf(stderr, "FAIL: missing guest_embed_tick/set_host_pump/effect_*/gpu3d_*/capture_*/import_* or mb_embed_* exports\n");
    return 1;
  }
  {
    HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
    dwm_get_attr = dwm ? (dwm_get_attr_fn)GetProcAddress(dwm, "DwmGetWindowAttribute") : NULL;
    dwm_set_attr = dwm ? (dwm_set_attr_fn)GetProcAddress(dwm, "DwmSetWindowAttribute") : NULL;
    dwm_flush = dwm ? (dwm_flush_fn)GetProcAddress(dwm, "DwmFlush") : NULL;
  }
  if (!guest_init || !guest_attach || !guest_detach || !guest_view || !guest_frames || !guest_has_ime || !guest_has_submit || !guest_has_label || !guest_btn_pressed || !guest_btn_clicks || !guest_btn_cx || !guest_btn_cy || !guest_focus || !guest_poke || !guest_composed || !guest_env_matches || !guest_app_visible || !guest_motion_at || !guest_motion_first || !guest_motion_mids) {
    fprintf(stderr, "FAIL: missing guest_embed_* exports\n");
    return 1;
  }

  if (!sys_stand_in(lib)) {
    fprintf(stderr, "FAIL: SetWinEventHook / SetTimer not found among the library's imports\n");
    return 1;
  }
  if (guest_init() != 1) {
    fprintf(stderr, "FAIL: guest_embed_init failed\n");
    return 1;
  }

  WNDCLASSEXW wc = {sizeof wc};
  wc.lpfnWndProc = host_wndproc;
  wc.hInstance = GetModuleHandleW(NULL);
  wc.lpszClassName = only_gate9_pump1 ? L"InvarEmbedHostTestWinG9" : L"InvarEmbedHostTestWin";
  RegisterClassExW(&wc);

  if (only_gate9_pump1) {
    return run_gate9_loop(&wc, guest_attach, guest_detach, guest_view, guest_frames, guest_poke, guest_tick,
                          guest_set_host_pump, set_presented, request_presented, cancel_presented,
                          guest_motion_at, guest_motion_first, guest_motion_mids, get_render_device, 1, 2, 1, &gate_t0);
  }

  HWND winA = CreateWindowExW(0, wc.lpszClassName, L"Host A", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                              80, 80, 320, 520, NULL, NULL, wc.hInstance, NULL);
  HWND winB = CreateWindowExW(0, wc.lpszClassName, L"Host B", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                              440, 80, 320, 520, NULL, NULL, wc.hInstance, NULL);
  if (!winA || !winB) {
    fprintf(stderr, "FAIL: CreateWindowExW host windows failed\n");
    return 1;
  }

  int widA = guest_attach((void *)winA, "WinSidebar-A", 0);
  int widB = guest_attach((void *)winB, "WinSidebar-B", 0);
  if (widA <= 0 || widB <= 0 || widA == widB) {
    fprintf(stderr, "FAIL: attach wids A=%d B=%d\n", widA, widB);
    return 1;
  }

  pump_ms(300);
  int fA = guest_frames(widA);
  int fB = guest_frames(widB);
  if (fA <= 0 || fB <= 0) {
    fprintf(stderr, "FAIL: frames not rendered (fA=%d, fB=%d)\n", fA, fB);
    return 1;
  }

  // Click TextField in Surface A (~x=150, y=95) and send Chinese Unicode WM_CHAR + VK_RETURN.
  HWND childA = (HWND)guest_view(widA);
  LPARAM lpClick = MAKELPARAM(150, 95);
  SendMessageW(childA, WM_LBUTTONDOWN, MK_LBUTTON, lpClick);
  SendMessageW(childA, WM_LBUTTONUP, 0, lpClick);
  pump_ms(60);
  const WCHAR text[] = L"\u4f60\u597dInvar";
  for (int i = 0; text[i]; i++) {
    SendMessageW(childA, WM_CHAR, (WPARAM)text[i], 0);
  }
  pump_ms(80);
  int imeOk = guest_has_ime(widA, "\xe4\xbd\xa0\xe5\xa5\xbdInvar");
  SendMessageW(childA, WM_KEYDOWN, VK_RETURN, 0);
  SendMessageW(childA, WM_KEYUP, VK_RETURN, 0);
  pump_ms(80);
  int submitOk = guest_has_submit(widA, "\xe4\xbd\xa0\xe5\xa5\xbdInvar");

  // Forward native keys to a texture surface without a child HWND.
  {
    init_fn attach_texture = (init_fn)GetProcAddress(lib, "guest_embed_attach_texture");
    focus_fn visible = (focus_fn)GetProcAddress(lib, "mb_embed_set_texture_visible");
    frames_fn ime_action = (frames_fn)GetProcAddress(lib, "mb_embed_get_ime_action");
    inject_vk_fn inject_vk = (inject_vk_fn)GetProcAddress(lib, "mb_embed_inject_vk");
    init_fn held = (init_fn)GetProcAddress(lib, "mb_host_non_mod_keys_held");
    frames_fn downs = (frames_fn)GetProcAddress(lib, "guest_embed_key_down_count");
    frames_fn ups = (frames_fn)GetProcAddress(lib, "guest_embed_key_up_count");
    frames_fn last_key = (frames_fn)GetProcAddress(lib, "guest_embed_last_key");
    frames_fn space_on = (frames_fn)GetProcAddress(lib, "guest_embed_space_on_count");
    frames_fn space_off = (frames_fn)GetProcAddress(lib, "guest_embed_space_off_count");
    if (!space_on || !space_off || !visible || !last_key || !attach_texture || !ime_action || !inject_vk ||
        !held || !downs || !ups) {
      fprintf(stderr, "FAIL: missing texture keyboard exports\n");
      return 1;
    }
    int tex = attach_texture();
    if (tex <= 0 || guest_view(tex) || pump_until_frame(guest_frames, tex, 0, 2000) <= 0) {
      fprintf(stderr, "FAIL: texture input fixture did not draw (wid=%d)\n", tex);
      return 1;
    }
    int before = held();
    if (inject_vk(tex, 0, 0, 0) || inject_vk(tex, 0x10020u, 0x00390001u, 0) || held() != before) {
      fprintf(stderr, "FAIL: invalid texture virtual key accepted or counted\n");
      return 1;
    }
    inject_vk(tex, VK_PROCESSKEY, 0x002A0001u, 0);  // IME-wrapped Shift without a HIMC
    if (held() != before) {
      fprintf(stderr, "FAIL: texture IME modifier counted as a held key\n");
      return 1;
    }
    inject_vk(tex, VK_SHIFT, 0xC02A0001u, 1);
    int consumed = inject_vk(tex, VK_SPACE, 0x00390001u, 0);
    if (consumed != 1 || held() != before + 1 || downs(tex) != 1) {
      fprintf(stderr, "FAIL: texture Space down (held=%d, downs=%d)\n", held(), downs(tex));
      return 1;
    }
    inject_vk(tex, VK_SPACE, 0xC0390001u, 1);
    inject_vk(tex, VK_SPACE, 0xC0390001u, 1);
    if (held() != before || ups(tex) != 1) {
      fprintf(stderr, "FAIL: texture Space release (held=%d, ups=%d)\n", held(), ups(tex));
      return 1;
    }
    if (!inject_vk(tex, VK_SPACE, 0x00390001u, 0) || held() != before + 1 ||
        space_on(tex) != space_off(tex) + 1) {
      fprintf(stderr, "FAIL: texture Space was not held before hide\n");
      return 1;
    }
    visible(tex, 0);
    if (held() != before || ups(tex) != 2 || space_on(tex) != space_off(tex)) {
      fprintf(stderr, "FAIL: hiding texture left Space held or missed its release\n");
      return 1;
    }
    visible(tex, 1);
    consumed = inject_vk(tex, VK_RIGHT, 0x214D0001u, 0);
    if (consumed != 1 || last_key(tex) != 40) {
      fprintf(stderr, "FAIL: texture Alt+Right (consumed=%d, key=%d)\n", consumed, last_key(tex));
      return 1;
    }
    inject_vk(tex, VK_RIGHT, 0xE14D0001u, 1);
    if (inject_vk(tex, VK_F4, 0x203E0001u, 0) != 0) {
      fprintf(stderr, "FAIL: texture consumed Alt+F4\n");
      return 1;
    }
    inject_vk(tex, VK_F4, 0xE03E0001u, 1);
    guest_focus(tex, 1);
    inject_vk(tex, VK_RIGHT, 0x014D0001u, 0);  // flush the focus frame before mapping the key
    inject_vk(tex, VK_RIGHT, 0xC14D0001u, 1);
    if (ime_action(tex) != 7 || ime_action(widB) != 0) {
      fprintf(stderr, "FAIL: decimal IME action was not specific to the focused surface\n");
      return 1;
    }
    guest_detach(tex);
    consumed = inject_vk(tex, VK_SPACE, 0, 0);
    if (consumed != 0 || held() != before || ime_action(tex) || ime_action(-1) || ime_action(0) || ime_action(999)) {
      fprintf(stderr, "FAIL: detached or invalid texture accepted keyboard input or kept an IME action\n");
      return 1;
    }
  }

  // Detach Surface A and verify Surface B keeps rendering after resize!
  guest_detach(widA);
  int fB_before = guest_frames(widB);
  HWND childB = (HWND)guest_view(widB);
  SetWindowPos(childB, NULL, 0, 0, 340, 520, SWP_NOMOVE | SWP_NOZORDER);
  pump_ms(200);
  int fB_after = pump_until_frame(guest_frames, widB, fB_before, 1500);
  if (fB_after <= fB_before) {
    fprintf(stderr, "FAIL: Surface B stopped rendering after detach A (%d -> %d)\n", fB_before, fB_after);
    return 1;
  }

  log_gate_ms("startup+1..5", &gate_t0);
  // Gate 6: WM_DPICHANGED_AFTERPARENT (0x02E3) redraws Surface B, real Win32
  // SetCapture(winB) capture transfer cancels a held button press cleanly (0 stuck
  // pressed state, 0 bogus click), and L-down + M-down + L-up retains capture for M!
  int fB_pre_dpi = guest_frames(widB);
  SendMessageW(childB, 0x02E3, 0, 0);
  DWORD dpi_t0 = GetTickCount();
  int fB_post_dpi = pump_until_frame(guest_frames, widB, fB_pre_dpi, 1500);
  printf("Gate 6 WM_DPICHANGED_AFTERPARENT redrew Surface B after %lu ms\n", (unsigned long)(GetTickCount() - dpi_t0));
  if (fB_post_dpi <= fB_pre_dpi) {
    fprintf(stderr, "FAIL: Gate 6 WM_DPICHANGED_AFTERPARENT did not redraw Surface B (%d -> %d)\n",
            fB_pre_dpi, fB_post_dpi);
    return 1;
  }
  // Press down on CaptureBtn using its actual placed layout center scaled by childB DPI.
  int btn_cx = guest_btn_cx(widB);
  int btn_cy = guest_btn_cy(widB);
  if (btn_cx <= 0 || btn_cy <= 0) {
    fprintf(stderr, "FAIL: Gate 6 CaptureBtn has empty layout rect on wid=%d (cx=%d cy=%d)\n", widB, btn_cx, btn_cy);
    return 1;
  }
  UINT dpiB = GetDpiForWindow(childB);
  double scaleB = dpiB > 0 ? (double)dpiB / 96.0 : 1.0;
  int btn_px = (int)(btn_cx * scaleB + 0.5);
  int btn_py = (int)(btn_cy * scaleB + 0.5);
  LPARAM lpBtn = MAKELPARAM(btn_px, btn_py);
  SendMessageW(childB, WM_LBUTTONDOWN, MK_LBUTTON, lpBtn);
  pump_ms(60);
  if (guest_btn_pressed(widB) != 1) {
    fprintf(stderr,
            "FAIL: Gate 6 CaptureBtn not pressed after WM_LBUTTONDOWN (wid=%d dip=(%d,%d) px=(%d,%d) dpi=%u pressed=%d clicks=%d)\n",
            widB, btn_cx, btn_cy, btn_px, btn_py, dpiB, guest_btn_pressed(widB), guest_btn_clicks(widB));
    return 1;
  }
  // Steal capture via real Win32 SetCapture(winB) -> triggers real WM_CAPTURECHANGED on childB.
  SetCapture(winB);
  ReleaseCapture();
  pump_ms(60);
  if (guest_btn_pressed(widB) != 0 || guest_btn_clicks(widB) != 0) {
    fprintf(stderr, "FAIL: Gate 6 capture transfer did not cancel press cleanly (pressed=%d clicks=%d)\n",
            guest_btn_pressed(widB), guest_btn_clicks(widB));
    return 1;
  }
  // Dual-button capture order: L-down -> M-down -> L-up must keep capture on childB until M-up.
  SendMessageW(childB, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(40, 40));
  SendMessageW(childB, WM_MBUTTONDOWN, MK_LBUTTON | MK_MBUTTON, MAKELPARAM(40, 40));
  SendMessageW(childB, WM_LBUTTONUP, MK_MBUTTON, MAKELPARAM(40, 40));
  if (GetCapture() != childB) {
    fprintf(stderr, "FAIL: Gate 6 L-up released capture while middle button was still held\n");
    return 1;
  }
  SendMessageW(childB, WM_MBUTTONUP, 0, MAKELPARAM(40, 40));
  if (GetCapture() == childB) {
    fprintf(stderr, "FAIL: Gate 6 M-up did not release capture after both buttons released\n");
    return 1;
  }

  log_gate_ms("6", &gate_t0);
  // Gate 7: keys that come before the frame a surface's input method waits for (host.m's Gate 4d). A surface in a
  // host window not shown yet is given the focus from outside its frames, the window is shown, and two keys are sent
  // with no message pumped between: both MUST reach the field (the frame owed is drawn before the key is handled).
  // The same with the window already shown. Then what the surface shows is changed from outside with nothing of the
  // keyboard's in it: the keys that follow MUST draw no frame of their own.
  {
    HWND winC = CreateWindowExW(0, wc.lpszClassName, L"Host C", WS_OVERLAPPEDWINDOW, 800, 80, 320, 520, NULL, NULL,
                                wc.hInstance, NULL);
    int widC = winC ? guest_attach((void *)winC, "WinEarly", 0) : -1;
    HWND childC = widC > 0 ? (HWND)guest_view(widC) : NULL;
    if (!childC) {
      fprintf(stderr, "FAIL: Gate 7 attach into a hidden host window failed (wid=%d)\n", widC);
      return 1;
    }
    pump_ms(60);
    guest_focus(widC, 1);
    ShowWindow(winC, SW_SHOWNOACTIVATE);
    type_keys(childC, "ab");
    pump_ms(200);
    if (!guest_has_ime(widC, "ab")) {
      fprintf(stderr, "FAIL: Gate 7 keys typed as the window was shown, before its first frame, did not all reach the field (want \"ab\")\n");
      return 1;
    }
    guest_focus(widC, 0);
    pump_ms(200);
    guest_focus(widC, 1);
    type_keys(childC, "cd");
    pump_ms(200);
    if (!guest_has_ime(widC, "abcd")) {
      fprintf(stderr, "FAIL: Gate 7 keys typed right after the field was given the focus from outside did not all reach it (want \"abcd\")\n");
      return 1;
    }
    pump_ms(300);
    guest_poke(widC);
    int owedAt = guest_frames(widC);
    type_keys(childC, "ef");
    int drawnByKeys = guest_frames(widC) - owedAt;
    pump_ms(200);
    if (drawnByKeys != 0 || !guest_has_ime(widC, "abcdef")) {
      fprintf(stderr, "FAIL: Gate 7 keys with nothing of the input method owed drew %d frame(s) of their own (want 0, and \"abcdef\" typed)\n",
              drawnByKeys);
      return 1;
    }
    guest_detach(widC);
    DestroyWindow(winC);
    pump_ms(60);
  }

  log_gate_ms("7", &gate_t0);
  // Gate 7b: a web page in a surface with the keyboard, two surfaces one after the other: keys sent as the system's
  // come are asked of the app first, each once, as the window's its page is in (set_window_key_handler is a window's
  // own: one of the other's would count there).
  {
    frames_fn page_focused = (frames_fn)GetProcAddress(lib, "guest_embed_page_focused");
    frames_fn asked = (frames_fn)GetProcAddress(lib, "guest_embed_key_down_count");
    frames_fn last_key = (frames_fn)GetProcAddress(lib, "guest_embed_last_key");
    poke_fn focus_page = (poke_fn)GetProcAddress(lib, "guest_embed_focus_page");
    void (*set_flags)(int32_t, int32_t) = (void (*)(int32_t, int32_t))GetProcAddress(lib, "mb_embed_set_flags");
    // (Ctrl+L, F5, Ctrl+Page Up: code * 16 + mods as the app has them)
    static const struct { WORD vk; int ctrl, want; } keys[] = {
        {'L', 1, (1000 + 'l') * 16 + 2}, {VK_F5, 0, 46 * 16}, {VK_PRIOR, 1, 15 * 16 + 2}};
    enum { KEYS = sizeof keys / sizeof keys[0] };
    HWND winK[2];
    int widK[2];
    unsigned long front_ms[2], page_ms[2];
    for (int i = 0; i < 2; i++) {
      winK[i] = CreateWindowExW(0, wc.lpszClassName, L"Host K", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 60 + 440 * i, 80, 420,
                                320, NULL, NULL, wc.hInstance, NULL);
      widK[i] = winK[i] ? guest_attach((void *)winK[i], "PageKeys", 0) : -1;
      if (widK[i] <= 0) {
        fprintf(stderr, "FAIL: Gate 7b attach failed (wid=%d)\n", widK[i]);
        return 1;
      }
    }
    for (int i = 0; i < 2; i++) {
      DWORD t0 = GetTickCount();
      if (!to_front(winK[i])) {
        fprintf(stderr, "FAIL: Gate 7b window %d could not be brought to the front\n", i);
        return 1;
      }
      front_ms[i] = GetTickCount() - t0;
      t0 = GetTickCount();
      while (!page_focused(widK[i]) && GetTickCount() - t0 < 20000) {
        guest_poke(widK[i]);
        pump_ms(50);
      }
      if (!page_focused(widK[i])) {
        fprintf(stderr, "FAIL: Gate 7b surface %d's page was not given the keyboard in 20 s\n", widK[i]);
        return 1;
      }
      page_ms[i] = GetTickCount() - t0;
      for (int k = 0; k < KEYS; k++) {
        int had = asked(widK[i]);
        INPUT in[4] = {0};
        int n = 0;
        for (int up = 0; up < 2; up++) {
          for (int c = 0; c < 2; c++) {
            int ctrl = c == up;
            if (ctrl && !keys[k].ctrl) continue;
            in[n].type = INPUT_KEYBOARD;
            in[n].ki.wVk = ctrl ? VK_CONTROL : keys[k].vk;
            in[n].ki.dwFlags = (up ? KEYEVENTF_KEYUP : 0) | (!ctrl && keys[k].vk == VK_PRIOR ? KEYEVENTF_EXTENDEDKEY : 0);
            n++;
          }
        }
        SendInput((UINT)n, in, sizeof in[0]);
        for (t0 = GetTickCount(); asked(widK[i]) == had && GetTickCount() - t0 < 3000;) pump_ms(10);
        pump_ms(50);
        if (asked(widK[i]) != had + 1 || last_key(widK[i]) != keys[k].want) {
          fprintf(stderr, "FAIL: Gate 7b surface %d, key 0x%x: asked %d time(s) (want 1), last %d (want %d)\n", widK[i],
                  keys[k].vk, asked(widK[i]) - had, last_key(widK[i]), keys[k].want);
          return 1;
        }
      }
    }
    if (asked(widK[0]) != KEYS || asked(widK[1]) != KEYS) {
      fprintf(stderr, "FAIL: Gate 7b asked %d and %d time(s), want %d each\n", asked(widK[0]), asked(widK[1]), (int)KEYS);
      return 1;
    }
    for (int i = 0; i < 2; i++) {
      guest_detach(widK[i]);
      DestroyWindow(winK[i]);
    }
    // A non-activating surface's page asked for the keyboard outside its frames, before its web view is made and after:
    // never given it. Its flag taken off, given it as any.
    HWND winN = CreateWindowExW(0, wc.lpszClassName, L"Host N", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 60, 80, 420, 320, NULL,
                                NULL, wc.hInstance, NULL);
    int widN = winN ? guest_attach((void *)winN, "PageKeys", 0) : -1;
    if (widN <= 0) {
      fprintf(stderr, "FAIL: Gate 7b non-activating attach failed (wid=%d)\n", widN);
      return 1;
    }
    set_flags(widN, 1);  // (embed_flags.h MB_EMBED_NON_ACTIVATING)
    if (!to_front(winN)) {
      fprintf(stderr, "FAIL: Gate 7b window N could not be brought to the front\n");
      return 1;
    }
    int took = 0;
    for (DWORD t0 = GetTickCount(); !took && GetTickCount() - t0 < 1500;) {
      guest_poke(widN);
      focus_page(widN);
      pump_ms(50);
      took = page_focused(widN);
    }
    if (took) {
      fprintf(stderr, "FAIL: Gate 7b a non-activating surface's page took the keyboard\n");
      return 1;
    }
    set_flags(widN, 0);
    for (DWORD t0 = GetTickCount(); !page_focused(widN) && GetTickCount() - t0 < 10000;) {
      guest_poke(widN);
      pump_ms(50);
    }
    if (!page_focused(widN)) {
      fprintf(stderr, "FAIL: Gate 7b surface %d's page, activating again, was not given the keyboard in 10 s\n", widN);
      return 1;
    }
    guest_detach(widN);
    DestroyWindow(winN);
    pump_ms(60);
    printf("Gate 7b a page's keys asked of its own surface: %d each (in front after %lu and %lu ms, its page focused after %lu "
           "and %lu)\n",
           (int)KEYS, front_ms[0], front_ms[1], page_ms[0], page_ms[1]);
  }
  log_gate_ms("7b", &gate_t0);
  // Gate 7c: declarative hit rects on a WS_CHILD embedded surface (WM_NCHITTEST returns HTCLIENT inside,
  // HTTRANSPARENT outside, and HTCLIENT again after clearing with an empty array).
  {
    void (*set_hit_rect)(int32_t, double, double, double, double) =
        (void (*)(int32_t, double, double, double, double))GetProcAddress(lib, "guest_embed_set_hit_rect");
    if (!set_hit_rect) {
      fprintf(stderr, "FAIL: Gate 7c guest_embed_set_hit_rect export missing\n");
      return 1;
    }
    HWND winH = CreateWindowExW(0, wc.lpszClassName, L"Host H", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 60, 80, 320, 240,
                                NULL, NULL, wc.hInstance, NULL);
    int widH = winH ? guest_attach((void *)winH, "HitRects", 1) : -1;
    HWND childH = widH > 0 ? (HWND)guest_view(widH) : NULL;
    if (widH <= 0 || !childH) {
      fprintf(stderr, "FAIL: Gate 7c attach failed (wid=%d)\n", widH);
      return 1;
    }
    pump_ms(30);
    // Compute screen points scaled by the child window's DPI so the test passes at any scale factor.
    UINT dpi = 96;
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    UINT (WINAPI *get_dpi)(HWND) = u32 ? (UINT (WINAPI *)(HWND))GetProcAddress(u32, "GetDpiForWindow") : NULL;
    if (get_dpi) dpi = get_dpi(childH);
    if (dpi == 0) dpi = 96;
    double scale = (double)dpi / 96.0;
    POINT pt_in = {(LONG)(50.0 * scale), (LONG)(40.0 * scale)};
    POINT pt_out = {(LONG)(160.0 * scale), (LONG)(120.0 * scale)};
    ClientToScreen(childH, &pt_in);
    ClientToScreen(childH, &pt_out);
    set_hit_rect(widH, 20.0, 20.0, 80.0, 60.0);
    LRESULT h_in = SendMessageW(childH, WM_NCHITTEST, 0, MAKELPARAM(pt_in.x, pt_in.y));
    LRESULT h_out = SendMessageW(childH, WM_NCHITTEST, 0, MAKELPARAM(pt_out.x, pt_out.y));
    if (h_in != HTCLIENT || h_out != HTTRANSPARENT) {
      fprintf(stderr, "FAIL: Gate 7c expected HTCLIENT/HTTRANSPARENT, got %lld/%lld\n", (long long)h_in,
              (long long)h_out);
      guest_detach(widH);
      DestroyWindow(winH);
      return 1;
    }
    // Right button held (no SetCapture): WM_NCHITTEST outside hit_rects must stay HTCLIENT so WM_RBUTTONUP arrives.
    POINT c_in = {(LONG)(50.0 * scale), (LONG)(40.0 * scale)};
    SendMessageW(childH, WM_RBUTTONDOWN, MK_RBUTTON, MAKELPARAM(c_in.x, c_in.y));
    LRESULT h_rdown = SendMessageW(childH, WM_NCHITTEST, 0, MAKELPARAM(pt_out.x, pt_out.y));
    SendMessageW(childH, WM_RBUTTONUP, 0, MAKELPARAM(c_in.x, c_in.y));
    LRESULT h_rup = SendMessageW(childH, WM_NCHITTEST, 0, MAKELPARAM(pt_out.x, pt_out.y));
    if (h_rdown != HTCLIENT || h_rup != HTTRANSPARENT) {
      fprintf(stderr, "FAIL: Gate 7c expected right-down HTCLIENT/up HTTRANSPARENT, got %lld/%lld\n",
              (long long)h_rdown, (long long)h_rup);
      guest_detach(widH);
      DestroyWindow(winH);
      return 1;
    }
    set_hit_rect(widH, 0.0, 0.0, 0.0, 0.0);
    LRESULT h_clr = SendMessageW(childH, WM_NCHITTEST, 0, MAKELPARAM(pt_out.x, pt_out.y));
    if (h_clr != HTCLIENT) {
      fprintf(stderr, "FAIL: Gate 7c expected HTCLIENT after clear, got %lld\n", (long long)h_clr);
      guest_detach(widH);
      DestroyWindow(winH);
      return 1;
    }
    guest_detach(widH);
    DestroyWindow(winH);
    printf("Gate 7c embedded WS_CHILD hit_rects WM_NCHITTEST ok\n");
  }
  log_gate_ms("7c", &gate_t0);
  // Gate 9: the host's receipt of a surface's next frame presented (mb_embed_request_presented), as a host that keeps a
  // control of its own over a surface till its content is presented uses it, with the library's own clock (its timer)
  // and with the host's (guest_embed_set_host_pump + guest_embed_tick every 16 ms), real presents only. Each
  // (wid, ticket) told exactly once where it is told:
  //   (1) at rest, content unchanged: by the frame the ask asked, and no frames asked after it;
  //   (2) withdrawn at once: never; withdrawn and asked again: only the new one;
  //   (3) its host (root) window minimized: never told nor drawn while minimized (no frame in the 600 ms after 300 ms);
  //       told once restored, with nothing else asked; (3b) the child itself hidden: never told while hidden, told once
  //       shown; (3c) an ancestor container hidden under a sibling placeholder, then shown, and the child hidden and
  //       shown by SetWindowPos: the same. (A refused or occluded receipt frame's retry over the renderer's own present
  //       results: packages/host/tests/win_vbuf_test.cpp 16a and embed_receipt_test.c.)
  //       (3d) minimized just as its frame's Present was refused: nothing drawn till it is restored, then told once.
  //       (3e) no receipt asked, its content changed while minimized: nothing drawn, and once restored a frame, its motion
  //       where the clock has it by then in the first one. Own timer: by the system's event alone, by a look a second on
  //       alone, by a message of its own alone, and with none of them no frame. Host pump: by the tick;
  //   (4) continuous changes: once;
  //   (5) two surfaces, one detached from inside its own receipt: each told once, its own ticket;
  //   (6) a surface detached and its slot given to another: the old ticket never told, the new surface's own told once.
  //   (7) its host window closed under a ticket (before guest_detach): never told; the next surface's own told once.
  // None comes inside a call of the host's into the library (none of them runs a loop).
  if (run_gate9_loop(&wc, guest_attach, guest_detach, guest_view, guest_frames, guest_poke, guest_tick,
                     guest_set_host_pump, set_presented, request_presented, cancel_presented, guest_motion_at,
                     guest_motion_first, guest_motion_mids, get_render_device, 0, skip_gate9_pump1 ? 1 : 2, 0, &gate_t0) != 0) {
    return 1;
  }

  // 50 attach/detach cycles (including real NULL parent -> SetParent -> ShowWindow path).
  for (int i = 0; i < 50; i++) {
    int use_null = (i % 2 == 1);
    int w = guest_attach(use_null ? NULL : (void *)winA, "Cycle", i % 2);
    if (w <= 0) {
      fprintf(stderr, "FAIL: cycle %d attach failed\n", i);
      return 1;
    }
    if (use_null) {
      HWND ch = (HWND)guest_view(w);
      if (!ch) {
        fprintf(stderr, "FAIL: cycle %d null child hwnd\n", i);
        return 1;
      }
      SetParent(ch, winA);
      ShowWindow(ch, SW_SHOW);
    }
    if (i % 10 == 0) pump_ms(20);
    guest_detach(w);
  }

  log_gate_ms("9", &gate_t0);
  // Gate 5b: Host destroys parent HWND BEFORE calling guest_detach; re-attaching
  // into the recycled wid slot must build a fresh working Pion window tree and
  // NEVER post WM_QUIT!
  HWND winTemp = CreateWindowExW(0, wc.lpszClassName, L"Host Temp", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                 200, 200, 300, 420, NULL, NULL, wc.hInstance, NULL);
  int widTemp = guest_attach((void *)winTemp, "HostDestroyed", 0);
  if (widTemp <= 0) {
    fprintf(stderr, "FAIL: Gate 5b temp attach failed\n");
    return 1;
  }
  pump_ms(80);
  DestroyWindow(winTemp);
  pump_ms(80);
  int widReused = guest_attach((void *)winA, "ReusedAfterHostDestroy", 0);
  if (widReused <= 0 || widReused != widTemp) {
    fprintf(stderr, "FAIL: Gate 5b expected slot reuse widReused=%d == widTemp=%d\n", widReused, widTemp);
    return 1;
  }
  pump_ms(200);
  int fReused = guest_frames(widReused);
  int reusedLabelOk = guest_has_label(widReused, "ReusedAfterHostDestroy");
  guest_detach(widReused);
  if (fReused <= 0 || !reusedLabelOk) {
    fprintf(stderr, "FAIL: Gate 5b reused slot did not build fresh tree (frames=%d labelOk=%d)\n",
            fReused, reusedLabelOk);
    return 1;
  }

  log_gate_ms("5b", &gate_t0);
  // Gate 5c: a surface pressed (its child holding the mouse capture, as a context menu's does from WM_LBUTTONDOWN),
  // then parked by the host (hidden, SetParent(child, HWND_MESSAGE)) and detached while still pressed. The capture
  // MUST be let go before the child is destroyed (its WM_CAPTURECHANGED before its WM_DESTROY: a parked child is
  // destroyed without one), no window of the thread left holding it, and the slot given again MUST work. Run twice:
  // (i) the host only watching; (ii) the host destroying the child itself from inside that WM_CAPTURECHANGED (the
  // detach then finds its slot closed already: nothing closed twice, no WM_QUIT, the slot given again works).
  for (int pass = 0; pass < 2; pass++) {
    int widP = guest_attach((void *)winA, "ParkedCapture", 0);
    HWND childP = widP > 0 ? (HWND)guest_view(widP) : NULL;
    if (!childP) {
      fprintf(stderr, "FAIL: Gate 5c(%d) attach failed (wid=%d)\n", pass, widP);
      return 1;
    }
    pump_ms(80);
    SendMessageW(childP, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(40, 40));
    if (GetCapture() != childP) {
      fprintf(stderr, "FAIL: Gate 5c(%d) WM_LBUTTONDOWN did not take the capture (capture=%p child=%p)\n", pass,
              (void *)GetCapture(), (void *)childP);
      return 1;
    }
    ShowWindow(childP, SW_HIDE);
    HWND prevParent = SetParent(childP, HWND_MESSAGE);
    if (prevParent != winA || GetCapture() != childP) {
      fprintf(stderr, "FAIL: Gate 5c(%d) parking: SetParent gave %p (want winA %p), capture %p (want the child %p)\n",
              pass, (void *)prevParent, (void *)winA, (void *)GetCapture(), (void *)childP);
      return 1;
    }
    cap_watch_changed = cap_watch_destroyed = cap_watch_changed_first = 0;
    cap_watch_destroy_in_it = pass == 1;
    cap_watch_prev = (WNDPROC)SetWindowLongPtrW(childP, GWLP_WNDPROC, (LONG_PTR)cap_watch_wndproc);
    if (!cap_watch_prev) {
      fprintf(stderr, "FAIL: Gate 5c(%d) could not watch the parked child (%lu)\n", pass,
              (unsigned long)GetLastError());
      return 1;
    }
    guest_detach(widP);
    cap_watch_destroy_in_it = 0;
    HWND capAfter = GetCapture();
    int alive = IsWindow(childP);
    if (!cap_watch_changed || !cap_watch_changed_first || !cap_watch_destroyed || capAfter != NULL || alive ||
        g_quit_seen) {
      fprintf(stderr, "FAIL: Gate 5c(%d) parked pressed child detached: WM_CAPTURECHANGED %d (before WM_DESTROY %d), "
              "destroyed %d, capture after %p (want NULL), still a window %d, WM_QUIT %d\n", pass, cap_watch_changed,
              cap_watch_changed_first, cap_watch_destroyed, (void *)capAfter, alive, g_quit_seen);
      return 1;
    }
    pump_ms(60);
    int widP2 = guest_attach((void *)winA, "AfterParkedCapture", 0);
    if (widP2 != widP) {
      fprintf(stderr, "FAIL: Gate 5c(%d) expected slot reuse after the parked detach (%d, want %d)\n", pass, widP2,
              widP);
      return 1;
    }
    pump_ms(200);
    int fP2 = guest_frames(widP2);
    int labelP2 = guest_has_label(widP2, "AfterParkedCapture");
    HWND childP2 = (HWND)guest_view(widP2);
    SendMessageW(childP2, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(40, 40));
    int capP2 = GetCapture() == childP2;
    SendMessageW(childP2, WM_LBUTTONUP, 0, MAKELPARAM(40, 40));
    int relP2 = GetCapture() != childP2;
    guest_detach(widP2);
    if (fP2 <= 0 || !labelP2 || !capP2 || !relP2 || g_quit_seen) {
      fprintf(stderr, "FAIL: Gate 5c(%d) reused slot after the parked detach: frames %d, label %d, press took capture "
              "%d, up let it go %d, WM_QUIT %d\n", pass, fP2, labelP2, capP2, relP2, g_quit_seen);
      return 1;
    }
    printf("Gate 5c(%d) parked pressed child detached: capture let go before destroy, slot reused\n", pass);
  }

  log_gate_ms("5c", &gate_t0);
  // Gate 8: real-desktop regression for opaque fallback (clear_bg=2) -> runtime switch back to DComp composed.
  // Parent window paints solid red RGB(255,0,0). Start with INVAR_NO_DCOMP=1 so the surface draws an opaque light
  // (#edeae5) frame on its dedicated HTTRANSPARENT child HWND (own_hwnd), verify hit-testing stays on target_hwnd,
  // clear INVAR_NO_DCOMP so backoff switches back to DComp composed with a dark (#29251e) rounded card (radius=18),
  // verify own_hwnd is destroyed, hit-testing still hits target_hwnd, and real desktop pixels on the rounded corner
  // blend with the red parent (partial > 0) instead of a frozen stale opaque redirection surface.
  {
    WNDCLASSEXW rwc = {sizeof rwc};
    rwc.lpfnWndProc = red_host_wndproc;
    rwc.hInstance = GetModuleHandleW(NULL);
    rwc.lpszClassName = L"InvarRedOpaqueFallbackParent";
    RegisterClassExW(&rwc);

    HWND winRed = CreateWindowExW(WS_EX_TOPMOST, rwc.lpszClassName, L"RedFallbackHost",
                                  WS_POPUP | WS_VISIBLE, 120, 120, 220, 220,
                                  NULL, NULL, rwc.hInstance, NULL);
    if (!winRed) {
      fprintf(stderr, "FAIL: Gate 8 CreateWindowExW red parent failed\n");
      return 1;
    }
    ShowWindow(winRed, SW_SHOW);
    UpdateWindow(winRed);
    pump_ms(60);

    SetEnvironmentVariableW(L"INVAR_NO_DCOMP", L"1");
    int widOpt = guest_attach((void *)winRed, "OpaqueFallbackCard", 2);
    HWND childOpt = widOpt > 0 ? (HWND)guest_view(widOpt) : NULL;
    if (widOpt <= 0 || !childOpt) {
      SetEnvironmentVariableW(L"INVAR_NO_DCOMP", NULL);
      fprintf(stderr, "FAIL: Gate 8 attach clear_bg=2 under INVAR_NO_DCOMP=1 failed (wid=%d)\n", widOpt);
      return 1;
    }
    if (guest_composed(widOpt) != 0) {
      SetEnvironmentVariableW(L"INVAR_NO_DCOMP", NULL);
      fprintf(stderr, "FAIL: Gate 8 expected composed=0 under INVAR_NO_DCOMP=1, got %d\n", guest_composed(widOpt));
      return 1;
    }
    int fOpaque = pump_until_frame(guest_frames, widOpt, 0, 2000);
    pump_ms(80);
    if (fOpaque <= 0) {
      SetEnvironmentVariableW(L"INVAR_NO_DCOMP", NULL);
      fprintf(stderr, "FAIL: Gate 8 no opaque frame drawn (frames=%d)\n", fOpaque);
      return 1;
    }
    HWND ownChild = GetWindow(childOpt, GW_CHILD);
    if (!ownChild) {
      SetEnvironmentVariableW(L"INVAR_NO_DCOMP", NULL);
      fprintf(stderr, "FAIL: Gate 8 expected dedicated own_hwnd child during opaque fallback\n");
      return 1;
    }
    POINT hitPt = {110, 110};
    ClientToScreen(childOpt, &hitPt);
    HWND hitOpaque = WindowFromPoint(hitPt);
    if (hitOpaque != childOpt) {
      SetEnvironmentVariableW(L"INVAR_NO_DCOMP", NULL);
      fprintf(stderr, "FAIL: Gate 8 mouse hit during opaque fallback went to %p instead of target_hwnd %p (own=%p)\n",
              (void *)hitOpaque, (void *)childOpt, (void *)ownChild);
      return 1;
    }
    if (!guest_has_label(widOpt, "OpaqueFallbackCard")) {
      SetEnvironmentVariableW(L"INVAR_NO_DCOMP", NULL);
      fprintf(stderr, "FAIL: Gate 8 label check failed during opaque fallback\n");
      return 1;
    }

    // Verify win_life.h app_env / mb_host_env dynamic buffer handles >=520-char (2048-char) values
    // set via SetEnvironmentVariableW across the EXE/DLL boundary and clears cleanly.
    {
      WCHAR longW[2049];
      char longA[2049];
      for (int i = 0; i < 2048; i++) {
        char c = (char)('a' + (i % 26));
        longW[i] = (WCHAR)c;
        longA[i] = c;
      }
      longW[2048] = 0;
      longA[2048] = 0;
      SetEnvironmentVariableW(L"INVAR_LONG_ENV_TEST", longW);
      int longOk = guest_env_matches("INVAR_LONG_ENV_TEST", longA);
      SetEnvironmentVariableW(L"INVAR_LONG_ENV_TEST", NULL);
      int clearedOk = guest_env_matches("INVAR_LONG_ENV_TEST", "");
      if (!longOk || !clearedOk) {
        SetEnvironmentVariableW(L"INVAR_NO_DCOMP", NULL);
        fprintf(stderr, "FAIL: Gate 8 long env (2048 chars) check failed (longOk=%d clearedOk=%d)\n", longOk, clearedOk);
        return 1;
      }
    }

    // Clear INVAR_NO_DCOMP and wait for backoff recovery back to DirectComposition composed mode AND
    // destruction of own_hwnd (which happens only after the first composed frame Presents and commits).
    int fBeforeClear = guest_frames(widOpt);
    SetEnvironmentVariableW(L"INVAR_NO_DCOMP", NULL);
    DWORD waitUntil = GetTickCount() + 4000;
    while ((LONG)(waitUntil - GetTickCount()) > 0 && !g_quit_seen) {
      pump_ms(20);
      if (guest_composed(widOpt) == 1 && GetWindow(childOpt, GW_CHILD) == NULL) break;
    }
    if (guest_composed(widOpt) != 1) {
      WCHAR envBuf[32] = {0};
      DWORD envLen = GetEnvironmentVariableW(L"INVAR_NO_DCOMP", envBuf, 32);
      fprintf(stderr,
              "FAIL: Gate 8 did not recover to composed=1 after clearing INVAR_NO_DCOMP (fBefore=%d fNow=%d ownChild=%p envLen=%lu)\n",
              fBeforeClear, guest_frames(widOpt), (void *)GetWindow(childOpt, GW_CHILD), (unsigned long)envLen);
      return 1;
    }
    if (GetWindow(childOpt, GW_CHILD) != NULL) {
      fprintf(stderr, "FAIL: Gate 8 own_hwnd was not destroyed after composed recovery\n");
      return 1;
    }
    pump_ms(120);
    int fAfterSwitch = guest_frames(widOpt);
    if (fAfterSwitch <= fBeforeClear) {
      fprintf(stderr, "FAIL: Gate 8 no composed frame drawn after recovery (%d -> %d)\n", fBeforeClear, fAfterSwitch);
      return 1;
    }
    HWND hitComposed = WindowFromPoint(hitPt);
    if (hitComposed != childOpt) {
      fprintf(stderr, "FAIL: Gate 8 mouse hit after composed switch went to %p instead of target_hwnd %p\n",
              (void *)hitComposed, (void *)childOpt);
      return 1;
    }

    // Capture real desktop pixels over the top-left 48x48 of childOpt via GetDC(NULL) + BitBlt.
    POINT tl = {0, 0};
    ClientToScreen(childOpt, &tl);
    const int capW = 48, capH = 48;
    HDC screenDC = GetDC(NULL);
    HDC memDC = CreateCompatibleDC(screenDC);
    BITMAPINFO bmi;
    ZeroMemory(&bmi, sizeof bmi);
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = capW;
    bmi.bmiHeader.biHeight = -capH;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    unsigned char *bits = NULL;
    HBITMAP dib = CreateDIBSection(memDC, &bmi, DIB_RGB_COLORS, (void **)&bits, NULL, 0);
    HGDIOBJ oldBmp = SelectObject(memDC, dib);
    BitBlt(memDC, 0, 0, capW, capH, screenDC, tl.x, tl.y, SRCCOPY);
    SelectObject(memDC, oldBmp);
    DeleteDC(memDC);
    ReleaseDC(NULL, screenDC);
    if (!bits) {
      DeleteObject(dib);
      fprintf(stderr, "FAIL: Gate 8 CreateDIBSection failed\n");
      return 1;
    }

    // Inspect corner (1,1), interior (40,40), and 20x20 rounded corner arc for red-blended partial pixels.
    int c1_idx = (1 * capW + 1) * 4;
    int c1_r = bits[c1_idx + 2], c1_g = bits[c1_idx + 1], c1_b = bits[c1_idx + 0];
    int in_idx = (40 * capW + 40) * 4;
    int in_r = bits[in_idx + 2], in_g = bits[in_idx + 1], in_b = bits[in_idx + 0];
    int partial = 0;
    for (int y = 0; y < 20; y++) {
      for (int x = 0; x < 20; x++) {
        int idx = (y * capW + x) * 4;
        int r = bits[idx + 2], g = bits[idx + 1], b = bits[idx + 0];
        if (r > 55 && r < 240 && (r - b) >= 30 && g <= 50) partial++;
      }
    }
    DeleteObject(dib);
    printf("Gate 8 opaque->composed desktop readback: corner=(%d,%d,%d) interior=(%d,%d,%d) partial=%d\n",
           c1_r, c1_g, c1_b, in_r, in_g, in_b, partial);
    if (c1_r < 230 || c1_g > 25 || c1_b > 25 || partial <= 0 || in_r > 65 || in_g > 60 || in_b > 55) {
      fprintf(stderr,
              "FAIL: Gate 8 rounded corner did not blend with red parent (corner=(%d,%d,%d) interior=(%d,%d,%d) partial=%d)\n",
              c1_r, c1_g, c1_b, in_r, in_g, in_b, partial);
      return 1;
    }
    guest_detach(widOpt);
    DestroyWindow(winRed);
    pump_ms(60);
  }

  guest_detach(widB);

  log_gate_ms("8", &gate_t0);
  // Gate 10: Windows embed app_visible() recovery after all remaining surfaces are
  // hidden and another surface detaches (win_closed -> tell_state -> app_visible=false).
  // Verify re-showing surface 1 via child ShowWindow, parent ShowWindow (no child
  // WM_SHOWWINDOW), and SetWindowPos(SWP_SHOWWINDOW) all restore app_visible=true
  // and resume rendering fresh frames.
  {
    HWND winV1 = CreateWindowExW(0, wc.lpszClassName, L"Host V1", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                 100, 100, 300, 360, NULL, NULL, wc.hInstance, NULL);
    HWND winV2 = CreateWindowExW(0, wc.lpszClassName, L"Host V2", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                 440, 100, 300, 360, NULL, NULL, wc.hInstance, NULL);
    int widV1 = winV1 ? guest_attach((void *)winV1, "Vis-1", 0) : -1;
    int widV2 = winV2 ? guest_attach((void *)winV2, "Vis-2", 0) : -1;
    HWND childV1 = widV1 > 0 ? (HWND)guest_view(widV1) : NULL;
    if (widV1 <= 0 || widV2 <= 0 || !childV1) {
      fprintf(stderr, "FAIL: Gate 10 attach failed (widV1=%d widV2=%d)\n", widV1, widV2);
      return 1;
    }
    if (pump_until_frame(guest_frames, widV1, 0, 2000) <= 0 || pump_until_frame(guest_frames, widV2, 0, 2000) <= 0) {
      fprintf(stderr, "FAIL: Gate 10 initial frames not rendered\n");
      return 1;
    }
    if (guest_app_visible() != 1) {
      fprintf(stderr, "FAIL: Gate 10 expected app_visible=1 with two visible surfaces\n");
      return 1;
    }

    // 10a: Hide childV1, detach widV2 -> app_visible drops to 0; ShowWindow(childV1, SW_SHOW) recovers it.
    ShowWindow(childV1, SW_HIDE);
    pump_ms(60);
    guest_detach(widV2);
    pump_ms(60);
    if (guest_app_visible() != 0) {
      fprintf(stderr, "FAIL: Gate 10a expected app_visible=0 after hiding childV1 and detaching widV2\n");
      return 1;
    }
    int fV1_a0 = guest_frames(widV1);
    ShowWindow(childV1, SW_SHOW);
    DWORD v_until = GetTickCount() + 2000;
    while ((LONG)(v_until - GetTickCount()) > 0 && !g_quit_seen) {
      pump_ms(16);
      if (guest_app_visible() == 1 && guest_frames(widV1) > fV1_a0) break;
    }
    if (guest_app_visible() != 1 || guest_frames(widV1) <= fV1_a0) {
      fprintf(stderr, "FAIL: Gate 10a child ShowWindow did not recover app_visible/frames (vis=%d frames %d -> %d)\n",
              guest_app_visible(), fV1_a0, guest_frames(widV1));
      return 1;
    }

    // 10b: Hide parent winV1, detach widV3 -> app_visible drops to 0; ShowWindow(winV1, SW_SHOW) recovers it.
    int widV3 = guest_attach((void *)winV2, "Vis-3", 0);
    if (widV3 <= 0 || pump_until_frame(guest_frames, widV3, 0, 2000) <= 0) {
      fprintf(stderr, "FAIL: Gate 10b attach widV3 failed\n");
      return 1;
    }
    ShowWindow(winV1, SW_HIDE);
    pump_ms(60);
    guest_detach(widV3);
    pump_ms(60);
    if (guest_app_visible() != 0) {
      fprintf(stderr, "FAIL: Gate 10b expected app_visible=0 after hiding parent winV1 and detaching widV3\n");
      return 1;
    }
    int fV1_b0 = guest_frames(widV1);
    ShowWindow(winV1, SW_SHOW);
    v_until = GetTickCount() + 2000;
    while ((LONG)(v_until - GetTickCount()) > 0 && !g_quit_seen) {
      pump_ms(16);
      if (guest_app_visible() == 1 && guest_frames(widV1) > fV1_b0) break;
    }
    if (guest_app_visible() != 1 || guest_frames(widV1) <= fV1_b0) {
      fprintf(stderr, "FAIL: Gate 10b parent ShowWindow did not recover app_visible/frames (vis=%d frames %d -> %d)\n",
              guest_app_visible(), fV1_b0, guest_frames(widV1));
      return 1;
    }

    // 10c: Hide childV1 via SetWindowPos(SWP_HIDEWINDOW), detach widV4 -> app_visible=0; SWP_SHOWWINDOW recovers it.
    int widV4 = guest_attach((void *)winV2, "Vis-4", 0);
    if (widV4 <= 0 || pump_until_frame(guest_frames, widV4, 0, 2000) <= 0) {
      fprintf(stderr, "FAIL: Gate 10c attach widV4 failed\n");
      return 1;
    }
    SetWindowPos(childV1, NULL, 0, 0, 0, 0, SWP_HIDEWINDOW | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    pump_ms(60);
    guest_detach(widV4);
    pump_ms(60);
    if (guest_app_visible() != 0) {
      fprintf(stderr, "FAIL: Gate 10c expected app_visible=0 after SWP_HIDEWINDOW and detaching widV4\n");
      return 1;
    }
    int fV1_c0 = guest_frames(widV1);
    SetWindowPos(childV1, NULL, 0, 0, 0, 0, SWP_SHOWWINDOW | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    v_until = GetTickCount() + 2000;
    while ((LONG)(v_until - GetTickCount()) > 0 && !g_quit_seen) {
      pump_ms(16);
      if (guest_app_visible() == 1 && guest_frames(widV1) > fV1_c0) break;
    }
    if (guest_app_visible() != 1 || guest_frames(widV1) <= fV1_c0) {
      fprintf(stderr, "FAIL: Gate 10c SetWindowPos(SWP_SHOWWINDOW) did not recover app_visible/frames (vis=%d frames %d -> %d)\n",
              guest_app_visible(), fV1_c0, guest_frames(widV1));
      return 1;
    }

    // 10d: Minimize winV1, its only surface's root, and hide it: app_visible drops to 0 with no word from the host and
    // nothing asked of the surface; brought back, it is 1 with a frame.
    for (int round = 0; round < 4; round++) {
      int hide = round & 1;
      const char *how = hide ? "hidden" : "minimized";
      DWORD v_t0 = GetTickCount();
      ShowWindow(winV1, hide ? SW_HIDE : SW_MINIMIZE);
      while (guest_app_visible() != 0 && GetTickCount() - v_t0 < 1000 && !g_quit_seen) pump_ms(5);
      int vis_min = guest_app_visible();
      DWORD v_t1 = GetTickCount();
      pump_ms(200);
      int fV1_d0 = guest_frames(widV1);
      DWORD v_t2 = GetTickCount();
      ShowWindow(winV1, hide ? SW_SHOW : SW_RESTORE);
      while ((guest_app_visible() != 1 || guest_frames(widV1) <= fV1_d0) && GetTickCount() - v_t2 < 2000 && !g_quit_seen)
        pump_ms(5);
      printf("Gate 10d root %s: app_visible=%d after %lu ms; back: app_visible=%d, %d frame(s) after %lu ms\n",
             how, vis_min, (unsigned long)(v_t1 - v_t0), guest_app_visible(), guest_frames(widV1) - fV1_d0,
             (unsigned long)(GetTickCount() - v_t2));
      if (vis_min != 0 || guest_app_visible() != 1 || guest_frames(widV1) <= fV1_d0) {
        fprintf(stderr, "FAIL: Gate 10d app_visible did not follow the root window %s and back\n", how);
        return 1;
      }
    }

    guest_detach(widV1);
    DestroyWindow(winV1);
    DestroyWindow(winV2);
    pump_ms(60);
    printf("Gate 10 embed app_visible recovery ok (child ShowWindow, parent ShowWindow, SetWindowPos, root minimized)\n");
  }

  log_gate_ms("10", &gate_t0);
  // Gate 11: mb_embed_present_now synchronously renders & commits a fresh frame for a hidden child HWND
  // (before SWP_SHOWWINDOW) and after same-size SWP_SHOWWINDOW (which sends no WM_SIZE/WM_SHOWWINDOW),
  // refreshing app_visible() to 1 and rejecting invalid wids with 0.
  {
    if (present_now(0) != 0 || present_now(-1) != 0 || present_now(999) != 0) {
      fprintf(stderr, "FAIL: Gate 11 — invalid wids must return 0 (0=%d -1=%d 999=%d)\n",
              present_now(0), present_now(-1), present_now(999));
      return 1;
    }
    HWND winP = CreateWindowExW(0, wc.lpszClassName, L"Host P", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                120, 120, 300, 360, NULL, NULL, wc.hInstance, NULL);
    int widP = winP ? guest_attach((void *)winP, "PresentNow", 0) : -1;
    HWND childP = widP > 0 ? (HWND)guest_view(widP) : NULL;
    if (widP <= 0 || !childP || pump_until_frame(guest_frames, widP, 0, 2000) <= 0) {
      fprintf(stderr, "FAIL: Gate 11 attach/initial frame failed (widP=%d)\n", widP);
      return 1;
    }
    ShowWindow(childP, SW_HIDE);
    pump_ms(60);
    if (IsWindowVisible(childP)) {
      fprintf(stderr, "FAIL: Gate 11 childP should be hidden after SW_HIDE\n");
      return 1;
    }
    guest_poke(widP);
    int fP0 = guest_frames(widP);
    int32_t pn0 = present_now(widP);
    int fP1 = guest_frames(widP);
    if (pn0 != 1 || fP1 <= fP0) {
      fprintf(stderr, "FAIL: Gate 11 mb_embed_present_now while hidden failed (ret=%d frames %d -> %d)\n",
              pn0, fP0, fP1);
      return 1;
    }
    SetWindowPos(childP, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    guest_poke(widP);
    int fP2 = guest_frames(widP);
    int32_t pn1 = present_now(widP);
    int fP3 = guest_frames(widP);
    int vis_after = guest_app_visible();
    if (pn1 != 1 || fP3 <= fP2 || vis_after != 1) {
      fprintf(stderr, "FAIL: Gate 11 mb_embed_present_now after SWP_SHOWWINDOW failed (ret=%d frames %d -> %d vis=%d)\n",
              pn1, fP2, fP3, vis_after);
      return 1;
    }
    guest_detach(widP);
    DestroyWindow(winP);
    pump_ms(60);
    printf("Gate 11 present_now ok (invalid wids -> 0, hidden -> 1 [%d->%d], SWP_SHOWWINDOW -> 1 [%d->%d], app_visible=%d)\n",
           fP0, fP1, fP2, fP3, vis_after);
  }

  log_gate_ms("11", &gate_t0);
  // Gate 11b: an embedded popup surface hidden, its visual cleared (mb_embed_clear_visual), drawn while hidden without
  // waiting for the compositor (mb_embed_present_now_ex(wid, MB_EMBED_PRESENT_NO_DWM_FLUSH)), then shown and drawn
  // again (flags 0): each 1 on a composed surface, frames drawn each time, invalid wids 0; frames go on after it.
  {
    if (clear_visual(0) != 0 || clear_visual(-1) != 0 || clear_visual(999) != 0 ||
        present_now_ex(0, EMBED_PRESENT_NO_DWM_FLUSH) != 0 || present_now_ex(-1, 0) != 0 ||
        present_now_ex(999, EMBED_PRESENT_NO_DWM_FLUSH) != 0) {
      fprintf(stderr, "FAIL: Gate 11b invalid wids must return 0\n");
      return 1;
    }
    HWND winQ = CreateWindowExW(0, wc.lpszClassName, L"Host Q", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                140, 140, 300, 360, NULL, NULL, wc.hInstance, NULL);
    int widQ = winQ ? guest_attach((void *)winQ, "ClearVisual", 1) : -1;
    HWND childQ = widQ > 0 ? (HWND)guest_view(widQ) : NULL;
    if (widQ <= 0 || !childQ || pump_until_frame(guest_frames, widQ, 0, 2000) <= 0) {
      fprintf(stderr, "FAIL: Gate 11b attach/initial frame failed (widQ=%d)\n", widQ);
      return 1;
    }
    if (guest_composed(widQ) != 1) {
      fprintf(stderr, "FAIL: Gate 11b expected a composed surface (composed=%d)\n", guest_composed(widQ));
      return 1;
    }
    ShowWindow(childQ, SW_HIDE);
    pump_ms(60);
    int cq = clear_visual(widQ);
    if (cq != 1) {
      fprintf(stderr, "FAIL: Gate 11b mb_embed_clear_visual on a hidden composed surface returned %d\n", cq);
      return 1;
    }
    guest_poke(widQ);
    int fQ0 = guest_frames(widQ);
    LARGE_INTEGER qf, q0, q1;
    QueryPerformanceFrequency(&qf);
    QueryPerformanceCounter(&q0);
    int32_t pq0 = present_now_ex(widQ, EMBED_PRESENT_NO_DWM_FLUSH);
    QueryPerformanceCounter(&q1);
    int fQ1 = guest_frames(widQ);
    double no_flush_ms = (double)(q1.QuadPart - q0.QuadPart) * 1000.0 / (double)qf.QuadPart;
    if (pq0 != 1 || fQ1 <= fQ0) {
      fprintf(stderr, "FAIL: Gate 11b present_now_ex(NO_DWM_FLUSH) after clear failed (ret=%d frames %d -> %d)\n",
              pq0, fQ0, fQ1);
      return 1;
    }
    SetWindowPos(childQ, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    guest_poke(widQ);
    int fQ2 = guest_frames(widQ);
    QueryPerformanceCounter(&q0);
    int32_t pq1 = present_now_ex(widQ, 0);
    QueryPerformanceCounter(&q1);
    int fQ3 = guest_frames(widQ);
    double flush_ms = (double)(q1.QuadPart - q0.QuadPart) * 1000.0 / (double)qf.QuadPart;
    if (pq1 != 1 || fQ3 <= fQ2) {
      fprintf(stderr, "FAIL: Gate 11b present_now_ex(0) after show failed (ret=%d frames %d -> %d)\n", pq1, fQ2, fQ3);
      return 1;
    }
    guest_poke(widQ);
    if (pump_until_frame(guest_frames, widQ, fQ3, 2000) <= fQ3) {
      fprintf(stderr, "FAIL: Gate 11b no ordinary frame after clear + present_now_ex\n");
      return 1;
    }
    guest_detach(widQ);
    if (clear_visual(widQ) != 0) {
      fprintf(stderr, "FAIL: Gate 11b mb_embed_clear_visual on a detached surface must return 0\n");
      return 1;
    }
    DestroyWindow(winQ);
    pump_ms(60);
    printf("Gate 11b clear_visual + present_now_ex ok (hidden NO_DWM_FLUSH -> 1 [%d->%d] %.2f ms, shown flags 0 -> 1 "
           "[%d->%d] %.2f ms)\n",
           fQ0, fQ1, no_flush_ms, fQ2, fQ3, flush_ms);
  }
  log_gate_ms("11b", &gate_t0);
  // Gate 11c: a warm-hidden popup surface placed and presented before it is shown (mb_embed_set_bounds, then
  // mb_embed_present_now_ex, MB_EMBED_PRESENT_SYNC_PARENT sizing it to its parent first), nothing shown by either;
  // its root window cloaked meanwhile by the library (mb_embed_set_root_cloaked), uncloaked as it is asked and as the
  // surface is detached while still asking it.
  {
    if (set_bounds(0, 0, 0, 10, 10) != 0 || set_bounds(-1, 0, 0, 10, 10) != 0 || set_bounds(999, 0, 0, 10, 10) != 0 ||
        set_root_cloaked(0, 1) != 0 || set_root_cloaked(999, 1) != 0) {
      fprintf(stderr, "FAIL: Gate 11c invalid wids must return 0\n");
      return 1;
    }
    HWND winR = CreateWindowExW(0, wc.lpszClassName, L"Host R", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                160, 160, 320, 260, NULL, NULL, wc.hInstance, NULL);
    int widR = winR ? guest_attach((void *)winR, "Prepresent", 1) : -1;
    HWND childR = widR > 0 ? (HWND)guest_view(widR) : NULL;
    if (widR <= 0 || !childR || pump_until_frame(guest_frames, widR, 0, 2000) <= 0) {
      fprintf(stderr, "FAIL: Gate 11c attach/initial frame failed (widR=%d)\n", widR);
      return 1;
    }
    ShowWindow(childR, SW_HIDE);
    pump_ms(60);
    if (set_bounds(widR, 0, 0, -1, 10) != 0 || set_bounds(widR, 0, 0, 10, -1) != 0) {
      fprintf(stderr, "FAIL: Gate 11c negative sizes must return 0\n");
      return 1;
    }
    RECT rc = {0, 0, 0, 0};
    int sb = set_bounds(widR, 4, 6, 120, 90);
    if (sb != 1 || !GetClientRect(childR, &rc) || rc.right != 120 || rc.bottom != 90 || IsWindowVisible(childR)) {
      fprintf(stderr, "FAIL: Gate 11c set_bounds while hidden (ret=%d client %ldx%ld visible=%d)\n", sb, rc.right,
              rc.bottom, IsWindowVisible(childR) ? 1 : 0);
      return 1;
    }
    guest_poke(widR);
    int fR0 = guest_frames(widR);
    int32_t pr0 = present_now_ex(widR, EMBED_PRESENT_NO_DWM_FLUSH);
    int fR1 = guest_frames(widR);
    if (pr0 != 1 || fR1 <= fR0 || IsWindowVisible(childR)) {
      fprintf(stderr, "FAIL: Gate 11c present at the set size while hidden (ret=%d frames %d -> %d)\n", pr0, fR0, fR1);
      return 1;
    }
    RECT prc = {0, 0, 0, 0};
    GetClientRect(winR, &prc);
    guest_poke(widR);
    int32_t pr1 = present_now_ex(widR, EMBED_PRESENT_SYNC_PARENT | EMBED_PRESENT_NO_DWM_FLUSH);
    int fR2 = guest_frames(widR);
    if (pr1 != 1 || fR2 <= fR1 || !GetClientRect(childR, &rc) || rc.right != prc.right || rc.bottom != prc.bottom ||
        IsWindowVisible(childR)) {
      fprintf(stderr, "FAIL: Gate 11c SYNC_PARENT (ret=%d frames %d -> %d client %ldx%ld parent %ldx%ld)\n", pr1, fR1,
              fR2, rc.right, rc.bottom, prc.right, prc.bottom);
      return 1;
    }
    int c_on = set_root_cloaked(widR, 1);
    int c_seen = host_cloaked(winR);
    if (c_on != 1 || c_seen != 1) {
      fprintf(stderr, "FAIL: Gate 11c set_root_cloaked(1) (ret=%d cloaked=%d)\n", c_on, c_seen);
      return 1;
    }
    ShowWindow(childR, SW_SHOWNA);
    int c_off = set_root_cloaked(widR, 0);
    int c_seen_off = host_cloaked(winR);
    if (c_off != 1 || c_seen_off != 0) {
      fprintf(stderr, "FAIL: Gate 11c set_root_cloaked(0) (ret=%d cloaked=%d)\n", c_off, c_seen_off);
      return 1;
    }
    if (set_root_cloaked(widR, 1) != 1) {
      fprintf(stderr, "FAIL: Gate 11c set_root_cloaked(1) again\n");
      return 1;
    }
    guest_detach(widR);
    pump_ms(60);
    int c_after = host_cloaked(winR);
    if (c_after != 0 || set_root_cloaked(widR, 0) != 0 || set_bounds(widR, 0, 0, 10, 10) != 0) {
      fprintf(stderr, "FAIL: Gate 11c detach must uncloak the root and refuse the wid (cloaked=%d)\n", c_after);
      return 1;
    }
    DestroyWindow(winR);
    pump_ms(60);
    printf("Gate 11c set_bounds + present_now_ex(SYNC_PARENT) + set_root_cloaked ok (hidden 120x90 [%d->%d], parent "
           "%ldx%ld [%d->%d], cloak seen %d/%d/%d)\n",
           fR0, fR1, prc.right, prc.bottom, fR1, fR2, c_seen, c_seen_off, c_after);
  }

  log_gate_ms("11c", &gate_t0);
  // Gate 12: embedded-mode capability queries (layer/mesh/shader/texture_warp/effect_layer == true;
  // overlay_warp/backdrop_warp == false; display_capture_stream reflects WGC availability and is
  // cross-checked against display_capture_stream_start in Gate 17).
  int gate12_dcs = 0;
  {
    int caps = guest_effect_caps();
    int b_layer = (caps & 1) ? 1 : 0;
    int b_mesh = (caps & 2) ? 1 : 0;
    int b_shader = (caps & 4) ? 1 : 0;
    int b_tw = (caps & 8) ? 1 : 0;
    int b_el = (caps & 16) ? 1 : 0;
    int b_ow = (caps & 32) ? 1 : 0;
    int b_bw = (caps & 64) ? 1 : 0;
    int b_dcs = (caps & 128) ? 1 : 0;
    int b_ti = (caps & 256) ? 1 : 0;
    gate12_dcs = b_dcs;
    if ((caps & 0x7F) != 0x1F || b_ti != 1) {
      fprintf(stderr,
              "FAIL: Gate 12 embed effect caps mask=0x%03x (want lower 7 bits 0x1f and texture_import=1: layer=%d mesh=%d shader=%d "
              "texture_warp=%d effect_layer=%d overlay_warp=%d backdrop_warp=%d; display_capture_stream=%d texture_import=%d)\n",
              caps, b_layer, b_mesh, b_shader, b_tw, b_el, b_ow, b_bw, b_dcs, b_ti);
      return 1;
    }
    printf("Gate 12 embed effect caps ok (mask=0x%03x: layer=%d mesh=%d shader=%d texture_warp=%d effect_layer=%d "
           "overlay_warp=%d backdrop_warp=%d display_capture_stream=%d [%s] texture_import=%d)\n",
           caps, b_layer, b_mesh, b_shader, b_tw, b_el, b_ow, b_bw, b_dcs,
           b_dcs ? "WGC available" : "WGC unavailable on this host", b_ti);
  }

  log_gate_ms("12", &gate_t0);
  // Gate 13: effect_layer R<->B swap shader on child HWND (desktop readback + is_active) and texture surface
  // (is_active + frame rendered; host_win has no D3D11 shared-texture readback).
  {
    HWND winE = CreateWindowExW(0, wc.lpszClassName, L"Host Effect", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                180, 120, 280, 220, NULL, NULL, wc.hInstance, NULL);
    SetWindowPos(winE, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    int widE = winE ? guest_attach((void *)winE, "EffectSwap", 0) : -1;
    HWND childE = widE > 0 ? (HWND)guest_view(widE) : NULL;
    if (widE <= 0 || !childE || pump_until_frame(guest_frames, widE, 0, 2000) <= 0) {
      fprintf(stderr, "FAIL: Gate 13 child attach/initial frame failed (widE=%d frames=%d)\n",
              widE, widE > 0 ? guest_frames(widE) : -1);
      return 1;
    }
    int active_child = guest_effect_active(widE);
    int r = -1, g = -1, b = -1;
    DWORD deadline = GetTickCount() + 2000;
    while ((LONG)(deadline - GetTickCount()) > 0 && !g_quit_seen) {
      present_now(widE);
      active_child = guest_effect_active(widE);
      if (active_child == 1 && read_child_pixel_rgb(childE, 80, 48, &r, &g, &b) && r < 70 && g < 80 && b > 190) break;
      pump_ms(30);
    }
    active_child = guest_effect_active(widE);
    if (active_child != 1 || r < 0 || r >= 70 || g >= 80 || b <= 190) {
      fprintf(stderr,
              "FAIL: Gate 13 effect_layer child HWND failed (active=%d center_rgb=(%d,%d,%d) want (~30,~40,~230) frames=%d)\n",
              active_child, r, g, b, guest_frames(widE));
      return 1;
    }
    guest_detach(widE);
    DestroyWindow(winE);
    pump_ms(40);

    // Texture surface: verify effect_layer activates, renders frames, and outputs swapped R<->B pixels.
    int texE = guest_attach_tex_mode("EffectSwap");
    int fTexE = texE > 0 ? pump_until_frame(guest_frames, texE, 0, 2000) : 0;
    int active_tex = texE > 0 ? guest_effect_active(texE) : -1;
    int tr = -1, tg = -1, tb = -1, ta = -1;
    if (texE > 0 && fTexE > 0) {
      DWORD tdl = GetTickCount() + 2000;
      while ((LONG)(tdl - GetTickCount()) > 0 && !g_quit_seen) {
        active_tex = guest_effect_active(texE);
        tr = guest_effect_read_center(texE, 0);
        tg = guest_effect_read_center(texE, 1);
        tb = guest_effect_read_center(texE, 2);
        ta = guest_effect_read_center(texE, 3);
        if (active_tex == 1 && tr >= 0 && tr < 70 && tg < 80 && tb > 190 && ta >= 240) break;
        pump_ms(30);
      }
    }
    if (texE <= 0 || guest_view(texE) != NULL || fTexE <= 0 || active_tex != 1 ||
        tr < 0 || tr >= 70 || tg >= 80 || tb <= 190 || ta < 240) {
      fprintf(stderr,
              "FAIL: Gate 13 effect_layer texture surface failed (texE=%d frames=%d active=%d center_rgba=(%d,%d,%d,%d) "
              "want (~30,~40,~230,255))\n",
              texE, fTexE, active_tex, tr, tg, tb, ta);
      return 1;
    }
    guest_detach(texE);
    printf("Gate 13 effect_layer ok (child active=%d center_rgb=(%d,%d,%d); texture active=%d center_rgba=(%d,%d,%d,%d) frames=%d)\n",
           active_child, r, g, b, active_tex, tr, tg, tb, ta, fTexE);
  }

  log_gate_ms("13", &gate_t0);
  // Gate 14: TextureWarp (ShaderTarget left-red/right-green -> identity + 1/4-right shift with WarpEdge::Transparent)
  // on child HWND (desktop readback) and texture surface (GPU target read_rgba + set/frame verification).
  {
    HWND winW = CreateWindowExW(0, wc.lpszClassName, L"Host Warp", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                200, 120, 280, 220, NULL, NULL, wc.hInstance, NULL);
    SetWindowPos(winW, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    int widW = winW ? guest_attach((void *)winW, "WarpDemo", 0) : -1;
    HWND childW = widW > 0 ? (HWND)guest_view(widW) : NULL;
    if (widW <= 0 || !childW || pump_until_frame(guest_frames, widW, 0, 2000) <= 0) {
      fprintf(stderr, "FAIL: Gate 14 child attach/initial frame failed (widW=%d)\n", widW);
      return 1;
    }
    int wsrc0 = guest_warp_src_drawn(widW);
    int wok0 = guest_warp_ok(widW);
    int lr = -1, lg = -1, lb = -1, rr = -1, rg = -1, rb = -1;
    DWORD deadline = GetTickCount() + 2000;
    while ((LONG)(deadline - GetTickCount()) > 0 && !g_quit_seen) {
      present_now(widW);
      wsrc0 = guest_warp_src_drawn(widW);
      wok0 = guest_warp_ok(widW);
      if (wsrc0 == 1 && wok0 == 1 &&
          read_child_pixel_rgb(childW, 48, 48, &lr, &lg, &lb) &&
          read_child_pixel_rgb(childW, 112, 48, &rr, &rg, &rb) &&
          lr > 180 && lg < 60 && lb < 60 && rr < 60 && rg > 170 && rb < 60) {
        break;
      }
      pump_ms(30);
    }
    if (wsrc0 != 1 || wok0 != 1 || lr <= 180 || lg >= 60 || lb >= 60 || rr >= 60 || rg <= 170 || rb >= 60) {
      fprintf(stderr,
              "FAIL: Gate 14 TextureWarp identity child failed (src_drawn=%d ok=%d left=(%d,%d,%d) right=(%d,%d,%d))\n",
              wsrc0, wok0, lr, lg, lb, rr, rg, rb);
      return 1;
    }

    int fW0 = guest_frames(widW);
    int set1 = guest_warp_set_mode(widW, 1);
    int fW1 = pump_until_frame(guest_frames, widW, fW0, 2000);
    int vr = -1, vg = -1, vb = -1, sr = -1, sg = -1, sb = -1;
    deadline = GetTickCount() + 2000;
    while ((LONG)(deadline - GetTickCount()) > 0 && !g_quit_seen) {
      present_now(widW);
      if (read_child_pixel_rgb(childW, 32, 48, &vr, &vg, &vb) &&
          read_child_pixel_rgb(childW, 80, 48, &sr, &sg, &sb) &&
          vr < 60 && vg < 60 && vb > 150 && sr > 180 && sg < 60 && sb < 60) {
        break;
      }
      pump_ms(30);
    }
    if (set1 != 1 || fW1 <= fW0 || vr >= 60 || vg >= 60 || vb <= 150 || sr <= 180 || sg >= 60 || sb >= 60) {
      fprintf(stderr,
              "FAIL: Gate 14 TextureWarp shifted child failed (set1=%d frames %d->%d vacated=(%d,%d,%d) want blue; "
              "shifted=(%d,%d,%d) want red)\n",
              set1, fW0, fW1, vr, vg, vb, sr, sg, sb);
      return 1;
    }
    guest_detach(widW);
    DestroyWindow(winW);
    pump_ms(40);

    // Texture surface: verify identity + shifted warp via set() and target read_rgba() under a bounded loop.
    int texW = guest_attach_tex_mode("WarpDemo");
    int fTexW0 = texW > 0 ? pump_until_frame(guest_frames, texW, 0, 2000) : 0;
    int twsrc0 = -1, twok0 = -1;
    int tl_r = -1, tl_g = -1, tl_b = -1, tl_a = -1;
    int tr_r = -1, tr_g = -1, tr_b = -1, tr_a = -1;
    if (texW > 0 && fTexW0 > 0) {
      DWORD tdl = GetTickCount() + 2000;
      while ((LONG)(tdl - GetTickCount()) > 0 && !g_quit_seen) {
        twsrc0 = guest_warp_src_drawn(texW);
        twok0 = guest_warp_ok(texW);
        tl_r = guest_warp_read_px(texW, 32, 32, 0);
        tl_g = guest_warp_read_px(texW, 32, 32, 1);
        tl_b = guest_warp_read_px(texW, 32, 32, 2);
        tl_a = guest_warp_read_px(texW, 32, 32, 3);
        tr_r = guest_warp_read_px(texW, 96, 32, 0);
        tr_g = guest_warp_read_px(texW, 96, 32, 1);
        tr_b = guest_warp_read_px(texW, 96, 32, 2);
        tr_a = guest_warp_read_px(texW, 96, 32, 3);
        if (twsrc0 == 1 && twok0 == 1 && tl_r > 180 && tl_g < 60 && tl_b < 60 && tl_a >= 240 &&
            tr_r >= 0 && tr_r < 60 && tr_g > 170 && tr_b < 60 && tr_a >= 240) {
          break;
        }
        pump_ms(30);
      }
    }
    if (texW <= 0 || guest_view(texW) != NULL || fTexW0 <= 0 || twsrc0 != 1 || twok0 != 1 || tl_r < 0 || tr_r < 0 ||
        tl_r <= 180 || tl_g >= 60 || tl_b >= 60 || tl_a < 240 ||
        tr_r >= 60 || tr_g <= 170 || tr_b >= 60 || tr_a < 240) {
      fprintf(stderr,
              "FAIL: Gate 14 TextureWarp identity texture surface failed (texW=%d frames=%d src_drawn=%d ok=%d "
              "left=(%d,%d,%d,%d) right=(%d,%d,%d,%d))\n",
              texW, fTexW0, twsrc0, twok0, tl_r, tl_g, tl_b, tl_a, tr_r, tr_g, tr_b, tr_a);
      return 1;
    }
    int tset1 = guest_warp_set_mode(texW, 1);
    int fTexW1 = pump_until_frame(guest_frames, texW, fTexW0, 2000);
    int tv_a = guest_warp_read_px(texW, 16, 32, 3);
    int ts_r = guest_warp_read_px(texW, 64, 32, 0);
    int ts_g = guest_warp_read_px(texW, 64, 32, 1);
    int ts_b = guest_warp_read_px(texW, 64, 32, 2);
    int ts_a = guest_warp_read_px(texW, 64, 32, 3);
    if (tset1 != 1 || fTexW1 <= fTexW0 || tv_a < 0 || ts_r < 0 || tv_a > 10 ||
        ts_r <= 180 || ts_g >= 60 || ts_b >= 60 || ts_a < 240) {
      fprintf(stderr,
              "FAIL: Gate 14 TextureWarp shifted texture surface failed (set1=%d frames %d->%d "
              "vacated_a=%d shifted=(%d,%d,%d,%d))\n",
              tset1, fTexW0, fTexW1, tv_a, ts_r, ts_g, ts_b, ts_a);
      return 1;
    }
    guest_detach(texW);
    printf("Gate 14 TextureWarp ok (child id L=(%d,%d,%d) R=(%d,%d,%d) shift vac=(%d,%d,%d) mid=(%d,%d,%d); "
           "texture id L=(%d,%d,%d,%d) R=(%d,%d,%d,%d) shift vac_a=%d mid=(%d,%d,%d,%d))\n",
           lr, lg, lb, rr, rg, rb, vr, vg, vb, sr, sg, sb,
           tl_r, tl_g, tl_b, tl_a, tr_r, tr_g, tr_b, tr_a, tv_a, ts_r, ts_g, ts_b, ts_a);
  }

  log_gate_ms("14", &gate_t0);
  // Gate 15: Cross-surface TextureWarp (ShaderTarget created & drawn on surface A, warped & displayed on surface B).
  {
    HWND winCA = CreateWindowExW(0, wc.lpszClassName, L"Host Cross A", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                 80, 140, 260, 200, NULL, NULL, wc.hInstance, NULL);
    HWND winCB = CreateWindowExW(0, wc.lpszClassName, L"Host Cross B", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                 360, 140, 280, 220, NULL, NULL, wc.hInstance, NULL);
    SetWindowPos(winCB, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    int widCA = winCA ? guest_attach((void *)winCA, "CrossSrcA", 0) : -1;
    if (widCA <= 0 || pump_until_frame(guest_frames, widCA, 0, 2000) <= 0) {
      fprintf(stderr, "FAIL: Gate 15 surface A attach/initial frame failed (widCA=%d)\n", widCA);
      return 1;
    }
    int widCB = winCB ? guest_attach((void *)winCB, "CrossDstB", 0) : -1;
    HWND childCB = widCB > 0 ? (HWND)guest_view(widCB) : NULL;
    if (widCB <= 0 || !childCB || pump_until_frame(guest_frames, widCB, 0, 2000) <= 0) {
      fprintf(stderr, "FAIL: Gate 15 surface B attach/initial frame failed (widCB=%d)\n", widCB);
      return 1;
    }
    int cstatus = guest_cross_status(widCB);
    int lr = -1, lg = -1, lb = -1, rr = -1, rg = -1, rb = -1;
    DWORD deadline = GetTickCount() + 2000;
    while ((LONG)(deadline - GetTickCount()) > 0 && !g_quit_seen) {
      present_now(widCB);
      cstatus = guest_cross_status(widCB);
      if (cstatus == 0xF &&
          read_child_pixel_rgb(childCB, 48, 48, &lr, &lg, &lb) &&
          read_child_pixel_rgb(childCB, 112, 48, &rr, &rg, &rb) &&
          lr > 180 && lg < 60 && lb < 60 && rr < 60 && rg > 170 && rb < 60) {
        break;
      }
      pump_ms(30);
    }
    cstatus = guest_cross_status(widCB);
    if (cstatus != 0xF || lr <= 180 || lg >= 60 || lb >= 60 || rr >= 60 || rg <= 170 || rb >= 60) {
      fprintf(stderr,
              "FAIL: Gate 15 cross-surface TextureWarp failed (status=0x%x [src_drawn=%d src_alive=%d tw_new=%d tw_set=%d] "
              "want 0xf; B left=(%d,%d,%d) right=(%d,%d,%d))\n",
              cstatus, (cstatus & 1) ? 1 : 0, (cstatus & 2) ? 1 : 0, (cstatus & 4) ? 1 : 0, (cstatus & 8) ? 1 : 0,
              lr, lg, lb, rr, rg, rb);
      return 1;
    }
    guest_detach(widCB);
    guest_detach(widCA);
    DestroyWindow(winCB);
    DestroyWindow(winCA);
    pump_ms(40);
    printf("Gate 15 cross-surface TextureWarp ok (status=0x%x B left=(%d,%d,%d) right=(%d,%d,%d))\n",
           cstatus, lr, lg, lb, rr, rg, rb);
  }

  log_gate_ms("15", &gate_t0);
  // Gate 16: Pion-layer 3D pass (host_gpu3d::install -> ui::gpu3d instanced 3 triangles + depth -> ShaderTarget::draw_3d)
  // on child HWND (desktop BitBlt readback + ShaderTarget::read_rgba + optional 4x MSAA) and texture surface (read_rgba).
  {
    int gcaps = guest_gpu3d_caps();
    int g_inst = (gcaps & 1) ? 1 : 0;
    int g_sup = (gcaps & 2) ? 1 : 0;
    int g_msaa4 = (gcaps & 4) ? 1 : 0;
    int g_ft = (gcaps & 8) ? 1 : 0;
    int g_fmsaa = (gcaps & 16) ? 1 : 0;
    if (!g_inst || !g_sup) {
      fprintf(stderr,
              "FAIL: Gate 16 gpu3d unavailable (caps=0x%02x: install=%d supported=%d msaa_4x=%d float_targets=%d float_msaa=%d)\n",
              gcaps, g_inst, g_sup, g_msaa4, g_ft, g_fmsaa);
      return 1;
    }

    HWND win3d = CreateWindowExW(0, wc.lpszClassName, L"Host 3D", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                 220, 120, 260, 260, NULL, NULL, wc.hInstance, NULL);
    SetWindowPos(win3d, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    int wid3d = win3d ? guest_attach((void *)win3d, "Gpu3dDemo", 0) : -1;
    HWND child3d = wid3d > 0 ? (HWND)guest_view(wid3d) : NULL;
    if (wid3d <= 0 || !child3d || pump_until_frame(guest_frames, wid3d, 0, 2000) <= 0) {
      fprintf(stderr, "FAIL: Gate 16 child attach/initial frame failed (wid3d=%d caps=0x%02x)\n", wid3d, gcaps);
      return 1;
    }
    int st3d = guest_gpu3d_status(wid3d);
    // Each pipeline is compiled on another thread and its target drawn once it is ready, the 4x one after the 1x.
    int drawn3d = g_msaa4 ? 0x1f : 0x7;
    // Desktop readback points (box placed at (16, 16) size 128x128):
    //   near overlap (48,80) -> dip (64,96) RED (z=0.2 drawn 1st beats z=0.7 green drawn 2nd; rules out no-depth)
    //   blue_over_red (76,83) -> dip (92,99) BLUE (z=0.1 drawn 3rd beats z=0.2 red drawn 1st; rules out constant-depth)
    //   far-only (22,106) -> dip (38,122) GREEN
    //   mid-only (96,90) -> dip (112,106) BLUE
    //   bg (112,16) -> dip (128,32) CLEAR (~26,31,41; lower bounds reject root ground (8,8,8))
    int nr = -1, ng = -1, nb = -1, fr = -1, fg = -1, fb = -1;
    int mr = -1, mg = -1, mb = -1, br = -1, bg = -1, bb = -1;
    int bor_r = -1, bor_g = -1, bor_b = -1;
    DWORD deadline = GetTickCount() + 10000;
    while ((LONG)(deadline - GetTickCount()) > 0 && !g_quit_seen) {
      present_now(wid3d);
      st3d = guest_gpu3d_status(wid3d);
      if ((st3d & drawn3d) == drawn3d &&
          read_child_pixel_rgb(child3d, 64, 96, &nr, &ng, &nb) &&
          read_child_pixel_rgb(child3d, 92, 99, &bor_r, &bor_g, &bor_b) &&
          read_child_pixel_rgb(child3d, 38, 122, &fr, &fg, &fb) &&
          read_child_pixel_rgb(child3d, 112, 106, &mr, &mg, &mb) &&
          read_child_pixel_rgb(child3d, 128, 32, &br, &bg, &bb) &&
          nr > 180 && ng < 60 && nb < 60 &&
          bor_r < 60 && bor_g < 90 && bor_b > 180 &&
          fr < 60 && fg > 170 && fb < 60 &&
          mr < 60 && mg < 90 && mb > 180 &&
          br > 16 && br < 60 && bg > 21 && bg < 65 && bb > 31 && bb < 75) {
        break;
      }
      pump_ms(30);
    }
    if ((st3d & 0x7) != 0x7 ||
        nr <= 180 || ng >= 60 || nb >= 60 ||
        bor_r >= 60 || bor_g >= 90 || bor_b <= 180 ||
        fr >= 60 || fg <= 170 || fb >= 60 ||
        mr >= 60 || mg >= 90 || mb <= 180 ||
        br <= 16 || br >= 60 || bg <= 21 || bg >= 65 || bb <= 31 || bb >= 75) {
      fprintf(stderr,
              "FAIL: Gate 16 child 3D desktop readback failed (caps=0x%02x status=0x%x [vb=%d p1x=%d d1x=%d p4x=%d d4x=%d] "
              "near=(%d,%d,%d) blue_over_red=(%d,%d,%d) far=(%d,%d,%d) mid=(%d,%d,%d) bg=(%d,%d,%d))\n",
              gcaps, st3d, (st3d & 1) ? 1 : 0, (st3d & 2) ? 1 : 0, (st3d & 4) ? 1 : 0,
              (st3d & 8) ? 1 : 0, (st3d & 16) ? 1 : 0,
              nr, ng, nb, bor_r, bor_g, bor_b, fr, fg, fb, mr, mg, mb, br, bg, bb);
      return 1;
    }

    // Direct ShaderTarget::read_rgba() check on 1x target.
    int tnr = guest_gpu3d_read_px(wid3d, 0, 48, 80, 0), tng = guest_gpu3d_read_px(wid3d, 0, 48, 80, 1), tnb = guest_gpu3d_read_px(wid3d, 0, 48, 80, 2);
    int tbor_r = guest_gpu3d_read_px(wid3d, 0, 76, 83, 0), tbor_g = guest_gpu3d_read_px(wid3d, 0, 76, 83, 1), tbor_b = guest_gpu3d_read_px(wid3d, 0, 76, 83, 2);
    int tfr = guest_gpu3d_read_px(wid3d, 0, 22, 106, 0), tfg = guest_gpu3d_read_px(wid3d, 0, 22, 106, 1), tfb = guest_gpu3d_read_px(wid3d, 0, 22, 106, 2);
    int tbr = guest_gpu3d_read_px(wid3d, 0, 112, 16, 0), tbg = guest_gpu3d_read_px(wid3d, 0, 112, 16, 1), tbb = guest_gpu3d_read_px(wid3d, 0, 112, 16, 2);
    if (tnr <= 180 || tng >= 60 || tnb >= 60 ||
        tbor_r < 0 || tbor_r >= 60 || tbor_g >= 90 || tbor_b <= 180 ||
        tfr >= 60 || tfg <= 170 || tfb >= 60 ||
        tbr <= 16 || tbr >= 60 || tbg <= 21 || tbg >= 65 || tbb <= 31 || tbb >= 75) {
      fprintf(stderr,
              "FAIL: Gate 16 child 3D target read_rgba failed (near=(%d,%d,%d) blue_over_red=(%d,%d,%d) far=(%d,%d,%d) bg=(%d,%d,%d))\n",
              tnr, tng, tnb, tbor_r, tbor_g, tbor_b, tfr, tfg, tfb, tbr, tbg, tbb);
      return 1;
    }

    // Optional 4x MSAA target check when msaa_4x cap is reported.
    // Edge pixel (48,48) sits on red's hypotenuse x+y=0 outside both green (x+y<=-0.2) and blue (x>=-0.05):
    // 2 subsamples hit red (230,26,26) and 2 hit clear bg (26,31,41), so theoretical 4x resolve is ~(128,29,34).
    // Asserting 90 < r < 170 && g < 60 && b < 70 rejects any silent 1x fallback (which gives r~230 or r~26).
    int m4_nr = -1, m4_ng = -1, m4_nb = -1, m4_fr = -1, m4_fg = -1, m4_fb = -1;
    int m4_br = -1, m4_bg = -1, m4_bb = -1, m4_er = -1, m4_eg = -1, m4_eb = -1;
    if (g_msaa4) {
      m4_nr = guest_gpu3d_read_px(wid3d, 1, 48, 80, 0);
      m4_ng = guest_gpu3d_read_px(wid3d, 1, 48, 80, 1);
      m4_nb = guest_gpu3d_read_px(wid3d, 1, 48, 80, 2);
      m4_fr = guest_gpu3d_read_px(wid3d, 1, 22, 106, 0);
      m4_fg = guest_gpu3d_read_px(wid3d, 1, 22, 106, 1);
      m4_fb = guest_gpu3d_read_px(wid3d, 1, 22, 106, 2);
      m4_br = guest_gpu3d_read_px(wid3d, 1, 112, 16, 0);
      m4_bg = guest_gpu3d_read_px(wid3d, 1, 112, 16, 1);
      m4_bb = guest_gpu3d_read_px(wid3d, 1, 112, 16, 2);
      m4_er = guest_gpu3d_read_px(wid3d, 1, 48, 48, 0);
      m4_eg = guest_gpu3d_read_px(wid3d, 1, 48, 48, 1);
      m4_eb = guest_gpu3d_read_px(wid3d, 1, 48, 48, 2);
      if ((st3d & 0x18) != 0x18 ||
          m4_nr <= 180 || m4_ng >= 60 || m4_nb >= 60 ||
          m4_fr >= 60 || m4_fg <= 170 || m4_fb >= 60 ||
          m4_br <= 16 || m4_br >= 60 || m4_bg <= 21 || m4_bg >= 65 || m4_bb <= 31 || m4_bb >= 75 ||
          m4_er <= 90 || m4_er >= 170 || m4_eg < 0 || m4_eg >= 60 || m4_eb < 0 || m4_eb >= 70) {
        fprintf(stderr,
                "FAIL: Gate 16 4x MSAA 3D target failed (status=0x%x near=(%d,%d,%d) far=(%d,%d,%d) bg=(%d,%d,%d) "
                "edge48=(%d,%d,%d) want (~128,~29,~34))\n",
                st3d, m4_nr, m4_ng, m4_nb, m4_fr, m4_fg, m4_fb, m4_br, m4_bg, m4_bb, m4_er, m4_eg, m4_eb);
        return 1;
      }
    }
    guest_detach(wid3d);
    DestroyWindow(win3d);
    pump_ms(40);

    // Texture surface 3D pass (verified via ShaderTarget::read_rgba under a bounded condition loop).
    int tex3d = guest_attach_tex_mode("Gpu3dDemo");
    int fTex3d = tex3d > 0 ? pump_until_frame(guest_frames, tex3d, 0, 2000) : 0;
    int tst3d = -1;
    int xnr = -1, xng = -1, xnb = -1, xbor_r = -1, xbor_g = -1, xbor_b = -1;
    int xfr = -1, xfg = -1, xfb = -1, xbr = -1, xbg = -1, xbb = -1;
    if (tex3d > 0 && fTex3d > 0) {
      DWORD tdl = GetTickCount() + 10000;
      while ((LONG)(tdl - GetTickCount()) > 0 && !g_quit_seen) {
        tst3d = guest_gpu3d_status(tex3d);
        xnr = guest_gpu3d_read_px(tex3d, 0, 48, 80, 0);
        xng = guest_gpu3d_read_px(tex3d, 0, 48, 80, 1);
        xnb = guest_gpu3d_read_px(tex3d, 0, 48, 80, 2);
        xbor_r = guest_gpu3d_read_px(tex3d, 0, 76, 83, 0);
        xbor_g = guest_gpu3d_read_px(tex3d, 0, 76, 83, 1);
        xbor_b = guest_gpu3d_read_px(tex3d, 0, 76, 83, 2);
        xfr = guest_gpu3d_read_px(tex3d, 0, 22, 106, 0);
        xfg = guest_gpu3d_read_px(tex3d, 0, 22, 106, 1);
        xfb = guest_gpu3d_read_px(tex3d, 0, 22, 106, 2);
        xbr = guest_gpu3d_read_px(tex3d, 0, 112, 16, 0);
        xbg = guest_gpu3d_read_px(tex3d, 0, 112, 16, 1);
        xbb = guest_gpu3d_read_px(tex3d, 0, 112, 16, 2);
        if ((tst3d & 0x7) == 0x7 &&
            xnr > 180 && xng < 60 && xnb < 60 &&
            xbor_r >= 0 && xbor_r < 60 && xbor_g < 90 && xbor_b > 180 &&
            xfr >= 0 && xfr < 60 && xfg > 170 && xfb < 60 &&
            xbr > 16 && xbr < 60 && xbg > 21 && xbg < 65 && xbb > 31 && xbb < 75) {
          break;
        }
        pump_ms(30);
      }
    }
    if (tex3d <= 0 || guest_view(tex3d) != NULL || fTex3d <= 0 || (tst3d & 0x7) != 0x7 ||
        xnr <= 180 || xng >= 60 || xnb >= 60 ||
        xbor_r < 0 || xbor_r >= 60 || xbor_g >= 90 || xbor_b <= 180 ||
        xfr < 0 || xfr >= 60 || xfg <= 170 || xfb >= 60 ||
        xbr <= 16 || xbr >= 60 || xbg <= 21 || xbg >= 65 || xbb <= 31 || xbb >= 75) {
      fprintf(stderr,
              "FAIL: Gate 16 texture surface 3D failed (tex3d=%d frames=%d status=0x%x near=(%d,%d,%d) "
              "blue_over_red=(%d,%d,%d) far=(%d,%d,%d) bg=(%d,%d,%d))\n",
              tex3d, fTex3d, tst3d, xnr, xng, xnb, xbor_r, xbor_g, xbor_b, xfr, xfg, xfb, xbr, xbg, xbb);
      return 1;
    }
    guest_detach(tex3d);
    if (g_msaa4) {
      printf("Gate 16 gpu3d ok (caps=0x%02x child desk near=(%d,%d,%d) bor=(%d,%d,%d) far=(%d,%d,%d) mid=(%d,%d,%d) bg=(%d,%d,%d); "
             "target near=(%d,%d,%d) bor=(%d,%d,%d) far=(%d,%d,%d) bg=(%d,%d,%d); msaa4 edge48=(%d,%d,%d); "
             "tex near=(%d,%d,%d) bor=(%d,%d,%d) far=(%d,%d,%d))\n",
             gcaps, nr, ng, nb, bor_r, bor_g, bor_b, fr, fg, fb, mr, mg, mb, br, bg, bb,
             tnr, tng, tnb, tbor_r, tbor_g, tbor_b, tfr, tfg, tfb, tbr, tbg, tbb, m4_er, m4_eg, m4_eb,
             xnr, xng, xnb, xbor_r, xbor_g, xbor_b, xfr, xfg, xfb);
    } else {
      printf("Gate 16 gpu3d ok (caps=0x%02x msaa_4x=0 skipped; child desk near=(%d,%d,%d) bor=(%d,%d,%d) far=(%d,%d,%d) mid=(%d,%d,%d) bg=(%d,%d,%d); "
             "target near=(%d,%d,%d) bor=(%d,%d,%d) far=(%d,%d,%d) bg=(%d,%d,%d); tex near=(%d,%d,%d) bor=(%d,%d,%d) far=(%d,%d,%d))\n",
             gcaps, nr, ng, nb, bor_r, bor_g, bor_b, fr, fg, fb, mr, mg, mb, br, bg, bb,
             tnr, tng, tnb, tbor_r, tbor_g, tbor_b, tfr, tfg, tfb, tbr, tbg, tbb,
             xnr, xng, xnb, xbor_r, xbor_g, xbor_b, xfr, xfg, xfb);
    }
  }

  log_gate_ms("16", &gate_t0);
  // Gate 17: Embedded display capture streams (child HWND + headless texture surface; owner registration,
  // static-desktop first frame, content & owner-exclusion pixel assertions, second frame after desktop change,
  // capture exclusion & restore, detach/owner-destroy ok=false on static desktop, mid-stream affinity preservation).
  {
    // Exercise the exported thread-safe prewarm from a host worker thread before starting any capture stream.
    HANDLE prewarm_th = CreateThread(NULL, 0, gate17_prewarm_thread, (LPVOID)host_cap_prewarm, 0, NULL);
    if (!prewarm_th || WaitForSingleObject(prewarm_th, 10000) != WAIT_OBJECT_0) {
      if (prewarm_th) CloseHandle(prewarm_th);
      fprintf(stderr, "FAIL: Gate 17 mb_host_display_capture_stream_prewarm worker thread failed\n");
      return 1;
    }
    CloseHandle(prewarm_th);

    WNDCLASSEXW mwc = {sizeof mwc};
    mwc.lpfnWndProc = cap_marker_wndproc;
    mwc.hInstance = wc.hInstance;
    mwc.lpszClassName = L"InvarCapMarkerWin";
    RegisterClassExW(&mwc);

    MONITORINFO mi;
    ZeroMemory(&mi, sizeof mi);
    mi.cbSize = (DWORD)sizeof mi;
    HMONITOR mon0 = MonitorFromWindow(winA, MONITOR_DEFAULTTONEAREST);
    if (!mon0 || !GetMonitorInfoW(mon0, &mi)) {
      fprintf(stderr, "FAIL: Gate 17 GetMonitorInfoW failed\n");
      return 1;
    }
    int mon_w = (int)(mi.rcMonitor.right - mi.rcMonitor.left);
    int mon_h = (int)(mi.rcMonitor.bottom - mi.rcMonitor.top);
    int mx = mi.rcMonitor.left + 64;
    int my = mi.rcMonitor.top + 64;
    int mw = 280, mh = 180;
    int ox = mx, oy = my, ow = 140, oh = 180;
    g_cap_marker_color = RGB(0, 255, 0);
    HWND winM = CreateWindowExW(WS_EX_TOPMOST, mwc.lpszClassName, L"CapMarker", WS_POPUP | WS_VISIBLE,
                                mx, my, mw, mh, NULL, NULL, wc.hInstance, NULL);
    HWND winCap = CreateWindowExW(WS_EX_TOPMOST | WS_EX_LAYERED, wc.lpszClassName, L"Host Capture", WS_POPUP | WS_VISIBLE,
                                  ox, oy, ow, oh, NULL, NULL, wc.hInstance, NULL);
    if (winCap) SetLayeredWindowAttributes(winCap, 0, 255, LWA_ALPHA);
    if (!winM || !winCap) {
      fprintf(stderr, "FAIL: Gate 17 marker/owner window creation failed\n");
      return 1;
    }
    if (dwm_set_attr) {
      BOOL disable_trans = TRUE;
      dwm_set_attr(winM, HOST_DWMWA_TRANSITIONS_FORCEDISABLED, &disable_trans, sizeof disable_trans);
      dwm_set_attr(winCap, HOST_DWMWA_TRANSITIONS_FORCEDISABLED, &disable_trans, sizeof disable_trans);
    }
    SetWindowPos(winM, HWND_TOPMOST, mx, my, mw, mh, SWP_SHOWWINDOW | SWP_NOACTIVATE);
    SetWindowPos(winCap, HWND_TOPMOST, ox, oy, ow, oh, SWP_SHOWWINDOW | SWP_NOACTIVATE);
    InvalidateRect(winM, NULL, TRUE);
    UpdateWindow(winM);
    SetCursorPos(mi.rcMonitor.left, mi.rcMonitor.top);
    int widCap = guest_attach((void *)winCap, "CapChild", 0);
    if (widCap <= 0 || pump_until_frame(guest_frames, widCap, 0, 2000) <= 0) {
      fprintf(stderr, "FAIL: Gate 17 child attach/initial frame failed (widCap=%d)\n", widCap);
      return 1;
    }
    if (dwm_flush) {
      dwm_flush();
      dwm_flush();
    }
    pump_ms(40);
    // 1. Unregistered owner must refuse _start.
    if (guest_cap_start(widCap) != 0) {
      fprintf(stderr, "FAIL: Gate 17 _start succeeded before registering capture owner\n");
      return 1;
    }
    // 2. Register top-level owner via ui::embed_set_capture_owner.
    if (guest_set_capture_owner(widCap, (void *)winCap) != 1) {
      fprintf(stderr, "FAIL: Gate 17 guest_embed_set_capture_owner(widCap, winCap) failed\n");
      return 1;
    }
    if (!gate12_dcs) {
      printf("Gate 17: display_capture_stream_supported() == false (Windows Graphics Capture unavailable on this host); "
             "asserting _start == 0 and skipping live capture checks\n");
      if (guest_cap_start(widCap) != 0) {
        fprintf(stderr, "FAIL: Gate 17 _start returned nonzero despite display_capture_stream_supported() == false\n");
        return 1;
      }
      int widTex = guest_attach_tex_mode("CapTex");
      if (widTex <= 0 || pump_until_frame(guest_frames, widTex, 0, 2000) <= 0) {
        fprintf(stderr, "FAIL: Gate 17 texture surface attach failed (widTex=%d)\n", widTex);
        return 1;
      }
      if (guest_cap_start(widTex) != 0 || guest_set_capture_owner(widTex, (void *)winCap) != 1 ||
          guest_cap_start(widTex) != 0) {
        fprintf(stderr, "FAIL: Gate 17 texture surface unregistered/unsupported check failed\n");
        return 1;
      }
      guest_detach(widTex);
      guest_detach(widCap);
      DestroyWindow(winCap);
      DestroyWindow(winM);
      pump_ms(40);
      printf("Gate 17 embed display capture ok (WGC unavailable; live capture sub-checks skipped)\n");
    } else {
      DWORD orig_aff = WDA_NONE;
      GetWindowDisplayAffinity(winCap, &orig_aff);
      if (!capture_service_stays("the support check")) return 1;
      guest_cap_reset();
      DWORD t_start = GetTickCount();
      int h1 = guest_cap_start(widCap);
      if (h1 <= 0) {
        fprintf(stderr, "FAIL: Gate 17 _start returned %d despite display_capture_stream_supported() == true\n", h1);
        return 1;
      }
      DWORD aff = 0;
      if (!GetWindowDisplayAffinity(winCap, &aff) || aff != WDA_EXCLUDEFROMCAPTURE) {
        fprintf(stderr, "FAIL: Gate 17 owner affinity=0x%lx after _start (want 0x%x)\n",
                (unsigned long)aff, WDA_EXCLUDEFROMCAPTURE);
        return 1;
      }
      // B2: Wait up to 3s on static desktop without touching any window; if no frame arrives, nudge non-owner M and wait up to 2s.
      int nudged = 0;
      DWORD deadline = GetTickCount() + 3000;
      while ((LONG)(deadline - GetTickCount()) > 0 && !g_quit_seen) {
        guest_tick();
        pump_ms(20);
        if (guest_cap_ok_frames() > 0 || guest_cap_end_count() > 0) break;
      }
      if (guest_cap_ok_frames() == 0 && guest_cap_end_count() == 0) {
        nudged = 1;
        InvalidateRect(winM, NULL, TRUE);
        UpdateWindow(winM);
        if (dwm_flush) dwm_flush();
        deadline = GetTickCount() + 2000;
        while ((LONG)(deadline - GetTickCount()) > 0 && !g_quit_seen) {
          guest_tick();
          pump_ms(20);
          if (guest_cap_ok_frames() > 0 || guest_cap_end_count() > 0) break;
        }
      }
      DWORD first_frame_ms = GetTickCount() - t_start;
      int got_w = guest_cap_last_w();
      int got_h = guest_cap_last_h();
      if (guest_cap_ok_frames() <= 0 || got_w != mon_w || got_h != mon_h) {
        fprintf(stderr, "FAIL: Gate 17 first capture frame failed (frames=%d ends=%d last_end_id=%d nudged=%d got=%dx%d want=%dx%d elapsed=%lu ms)\n",
                guest_cap_ok_frames(), guest_cap_end_count(), guest_cap_last_end_id(), nudged,
                got_w, got_h, mon_w, mon_h, (unsigned long)first_frame_ms);
        return 1;
      }
      // B4: Pixel content & owner exclusion check (dim=0 full resolution; coordinates relative to monitor origin).
      int ox_px = (ox - mi.rcMonitor.left) + ow / 2;
      int oy_px = (oy - mi.rcMonitor.top) + oh / 2;
      int mx_px = (mx - mi.rcMonitor.left) + ow + (mw - ow) / 2;
      int my_px = (my - mi.rcMonitor.top) + mh / 2;
      int or_ = -1, og_ = -1, ob_ = -1, oa_ = -1;
      int mr_ = -1, mg_ = -1, mb_ = -1, ma_ = -1;
      int px_ok = 0;
      DWORD px_deadline = GetTickCount() + 3000;
      while ((LONG)(px_deadline - GetTickCount()) > 0 && !g_quit_seen) {
        or_ = guest_cap_read_px(widCap, ox_px, oy_px, 0);
        og_ = guest_cap_read_px(widCap, ox_px, oy_px, 1);
        ob_ = guest_cap_read_px(widCap, ox_px, oy_px, 2);
        oa_ = guest_cap_read_px(widCap, ox_px, oy_px, 3);
        mr_ = guest_cap_read_px(widCap, mx_px, my_px, 0);
        mg_ = guest_cap_read_px(widCap, mx_px, my_px, 1);
        mb_ = guest_cap_read_px(widCap, mx_px, my_px, 2);
        ma_ = guest_cap_read_px(widCap, mx_px, my_px, 3);
        if (og_ > 200 && or_ >= 0 && or_ < 60 && ob_ >= 0 && ob_ < 60 &&
            mg_ > 200 && mr_ >= 0 && mr_ < 60 && mb_ >= 0 && mb_ < 60) {
          px_ok = 1;
          break;
        }
        if (guest_cap_end_count() > 0) break;
        InvalidateRect(winM, NULL, TRUE);
        UpdateWindow(winM);
        guest_tick();
        pump_ms(30);
      }
      printf("Gate 17 capture pixels: owner_center(%d,%d)=rgba(%d,%d,%d,%d) marker_exposed(%d,%d)=rgba(%d,%d,%d,%d)\n",
             ox_px, oy_px, or_, og_, ob_, oa_, mx_px, my_px, mr_, mg_, mb_, ma_);
      if (!px_ok) {
        fprintf(stderr, "FAIL: Gate 17 pixel content/exclusion check failed (ends=%d last_end_id=%d owner=rgba(%d,%d,%d,%d) marker=rgba(%d,%d,%d,%d))\n",
                guest_cap_end_count(), guest_cap_last_end_id(), or_, og_, ob_, oa_, mr_, mg_, mb_, ma_);
        return 1;
      }
      // B3: Second frame after changing marker window color (proves stream stays alive after first frame).
      int f_before_2nd = guest_cap_ok_frames();
      DWORD t_second = GetTickCount();
      g_cap_marker_color = RGB(0, 0, 255);
      InvalidateRect(winM, NULL, TRUE);
      UpdateWindow(winM);
      if (dwm_flush) dwm_flush();
      deadline = GetTickCount() + 3000;
      while ((LONG)(deadline - GetTickCount()) > 0 && !g_quit_seen) {
        guest_tick();
        pump_ms(20);
        if (guest_cap_ok_frames() > f_before_2nd || guest_cap_end_count() > 0) break;
      }
      DWORD second_frame_ms = GetTickCount() - t_second;
      if (guest_cap_ok_frames() <= f_before_2nd) {
        fprintf(stderr, "FAIL: Gate 17 second capture frame failed (frames=%d->%d ends=%d last_end_id=%d elapsed=%lu ms)\n",
                f_before_2nd, guest_cap_ok_frames(), guest_cap_end_count(), guest_cap_last_end_id(),
                (unsigned long)second_frame_ms);
        return 1;
      }
      printf("Gate 17 capture frames: nudged=%d first_frame_ms=%lu second_frame_ms=%lu\n",
             nudged, (unsigned long)first_frame_ms, (unsigned long)second_frame_ms);
      // Verify the second frame carries the updated blue marker content and still excludes owner O.
      int or2 = -1, og2 = -1, ob2 = -1, oa2 = -1;
      int mr2 = -1, mg2 = -1, mb2 = -1, ma2 = -1;
      int px2_ok = 0;
      DWORD px2_deadline = GetTickCount() + 3000;
      while ((LONG)(px2_deadline - GetTickCount()) > 0 && !g_quit_seen) {
        or2 = guest_cap_read_px(widCap, ox_px, oy_px, 0);
        og2 = guest_cap_read_px(widCap, ox_px, oy_px, 1);
        ob2 = guest_cap_read_px(widCap, ox_px, oy_px, 2);
        oa2 = guest_cap_read_px(widCap, ox_px, oy_px, 3);
        mr2 = guest_cap_read_px(widCap, mx_px, my_px, 0);
        mg2 = guest_cap_read_px(widCap, mx_px, my_px, 1);
        mb2 = guest_cap_read_px(widCap, mx_px, my_px, 2);
        ma2 = guest_cap_read_px(widCap, mx_px, my_px, 3);
        if (ob2 > 200 && or2 >= 0 && or2 < 60 && og2 >= 0 && og2 < 60 &&
            mb2 > 200 && mr2 >= 0 && mr2 < 60 && mg2 >= 0 && mg2 < 60) {
          px2_ok = 1;
          break;
        }
        if (guest_cap_end_count() > 0) break;
        InvalidateRect(winM, NULL, TRUE);
        UpdateWindow(winM);
        guest_tick();
        pump_ms(30);
      }
      printf("Gate 17 capture pixels after change: owner_center(%d,%d)=rgba(%d,%d,%d,%d) marker_exposed(%d,%d)=rgba(%d,%d,%d,%d)\n",
             ox_px, oy_px, or2, og2, ob2, oa2, mx_px, my_px, mr2, mg2, mb2, ma2);
      if (!px2_ok) {
        fprintf(stderr, "FAIL: Gate 17 second-frame pixel content/exclusion check failed (ends=%d last_end_id=%d owner=rgba(%d,%d,%d,%d) marker=rgba(%d,%d,%d,%d))\n",
                guest_cap_end_count(), guest_cap_last_end_id(), or2, og2, ob2, oa2, mr2, mg2, mb2, ma2);
        return 1;
      }
      guest_cap_stop(h1);
      aff = 0;
      if (!GetWindowDisplayAffinity(winCap, &aff) || aff != orig_aff) {
        fprintf(stderr, "FAIL: Gate 17 affinity not restored after _stop (got=0x%lx want=0x%lx)\n",
                (unsigned long)aff, (unsigned long)orig_aff);
        return 1;
      }
      if (!capture_service_stays("the last stream")) return 1;

      // 3a. ui::embed_detach stops its stream synchronously and restores affinity immediately (no ok=false message).
      guest_cap_reset();
      int h2 = guest_cap_start(widCap);
      aff = 0;
      if (h2 <= 0 || !GetWindowDisplayAffinity(winCap, &aff) || aff != WDA_EXCLUDEFROMCAPTURE) {
        fprintf(stderr, "FAIL: Gate 17 3a _start/affinity failed (h2=%d aff=0x%lx)\n", h2, (unsigned long)aff);
        return 1;
      }
      guest_detach(widCap);
      aff = 0;
      if (!GetWindowDisplayAffinity(winCap, &aff) || aff != orig_aff) {
        fprintf(stderr, "FAIL: Gate 17 3a ui::embed_detach did not immediately restore affinity (got=0x%lx want=0x%lx)\n",
                (unsigned long)aff, (unsigned long)orig_aff);
        return 1;
      }

      // Keep a live surface attached on winCap so subsequent ok=false system messages are delivered on its frames.
      int widCap2 = guest_attach((void *)winCap, "CapChild2", 0);
      int fCap2_0 = widCap2 > 0 ? pump_until_frame(guest_frames, widCap2, 0, 2000) : 0;
      if (widCap2 <= 0 || fCap2_0 <= 0) {
        fprintf(stderr, "FAIL: Gate 17 CapChild2 attach/initial frame failed (widCap2=%d)\n", widCap2);
        return 1;
      }
      // 3a (cont.): Pump at least one more frame on widCap2 before 3b resets counters and assert
      // ui::embed_detach(widCap) emitted no ok=false message.
      guest_poke(widCap2);
      if (pump_until_frame(guest_frames, widCap2, fCap2_0, 1000) <= fCap2_0) {
        fprintf(stderr, "FAIL: Gate 17 3a CapChild2 did not draw follow-up frame (frames=%d)\n",
                guest_frames(widCap2));
        return 1;
      }
      if (guest_cap_end_count() != 0) {
        fprintf(stderr, "FAIL: Gate 17 3a ui::embed_detach unexpectedly emitted ok=false (ends=%d last_end_id=%d)\n",
                guest_cap_end_count(), guest_cap_last_end_id());
        return 1;
      }

      // 3b. Host destroys surface's parent window directly while owner (winCap) remains alive:
      // stream ends by surface_wid, restores owner affinity, and delivers ok=false on widCap2's frame.
      HWND winPar = CreateWindowExW(0, wc.lpszClassName, L"Host Cap Doomed Parent", WS_POPUP | WS_VISIBLE,
                                    mi.rcMonitor.left + 400, mi.rcMonitor.top + 300, 160, 120,
                                    NULL, NULL, wc.hInstance, NULL);
      int widS = winPar ? guest_attach((void *)winPar, "CapDoomed", 0) : -1;
      if (!winPar || widS <= 0 || pump_until_frame(guest_frames, widS, 0, 2000) <= 0 ||
          guest_set_capture_owner(widS, (void *)winCap) != 1) {
        fprintf(stderr, "FAIL: Gate 17 3b doomed-parent setup failed (winPar=%p widS=%d)\n", (void *)winPar, widS);
        return 1;
      }
      guest_cap_reset();
      int h3_par = guest_cap_start(widS);
      aff = 0;
      if (h3_par <= 0 || !GetWindowDisplayAffinity(winCap, &aff) || aff != WDA_EXCLUDEFROMCAPTURE) {
        fprintf(stderr, "FAIL: Gate 17 3b _start/affinity failed (h3=%d aff=0x%lx)\n", h3_par, (unsigned long)aff);
        return 1;
      }
      DestroyWindow(winPar);
      pump_ms(20);
      aff = 0;
      if (!GetWindowDisplayAffinity(winCap, &aff) || aff != orig_aff) {
        fprintf(stderr, "FAIL: Gate 17 3b DestroyWindow(winPar) did not restore owner affinity (got=0x%lx want=0x%lx)\n",
                (unsigned long)aff, (unsigned long)orig_aff);
        return 1;
      }
      deadline = GetTickCount() + 1500;
      while ((LONG)(deadline - GetTickCount()) > 0 && !g_quit_seen) {
        guest_tick();
        pump_ms(20);
        if (guest_cap_end_count() > 0) break;
      }
      if (guest_cap_end_count() != 1 || guest_cap_last_end_id() != h3_par) {
        fprintf(stderr, "FAIL: Gate 17 3b DestroyWindow(winPar) did not deliver ok=false (ends=%d last_end_id=%d h3=%d aff=0x%lx)\n",
                guest_cap_end_count(), guest_cap_last_end_id(), h3_par, (unsigned long)aff);
        return 1;
      }
      guest_detach(widS);

      // 4. Owner destroyed while desktop is static -> embed_tick reports ok=false within deadline.
      HWND winOwner2 = CreateWindowExW(WS_EX_LAYERED, wc.lpszClassName, L"Host Cap Owner2", WS_POPUP | WS_VISIBLE,
                                       120, 120, 160, 120, NULL, NULL, wc.hInstance, NULL);
      if (winOwner2) SetLayeredWindowAttributes(winOwner2, 0, 255, LWA_ALPHA);
      if (!winOwner2 || guest_set_capture_owner(widCap2, (void *)winOwner2) != 1) {
        fprintf(stderr, "FAIL: Gate 17 owner-destroy setup failed\n");
        return 1;
      }
      guest_cap_reset();
      int h3 = guest_cap_start(widCap2);
      if (h3 <= 0) {
        fprintf(stderr, "FAIL: Gate 17 owner-destroy _start failed\n");
        return 1;
      }
      DestroyWindow(winOwner2);
      deadline = GetTickCount() + 1500;
      while ((LONG)(deadline - GetTickCount()) > 0 && !g_quit_seen) {
        guest_tick();
        pump_ms(20);
        if (guest_cap_end_count() > 0) break;
      }
      if (guest_cap_end_count() <= 0 || guest_cap_last_end_id() != h3) {
        fprintf(stderr, "FAIL: Gate 17 owner destroy did not report ok=false (ends=%d last_end_id=%d h3=%d)\n",
                guest_cap_end_count(), guest_cap_last_end_id(), h3);
        return 1;
      }

      // 5. Mid-stream embedder affinity change is preserved on stream end.
      HWND winOwner3 = CreateWindowExW(WS_EX_LAYERED, wc.lpszClassName, L"Host Cap Owner3", WS_POPUP | WS_VISIBLE,
                                       140, 140, 160, 120, NULL, NULL, wc.hInstance, NULL);
      if (winOwner3) SetLayeredWindowAttributes(winOwner3, 0, 255, LWA_ALPHA);
      if (!winOwner3 || guest_set_capture_owner(widCap2, (void *)winOwner3) != 1) {
        fprintf(stderr, "FAIL: Gate 17 mid-stream affinity setup failed\n");
        return 1;
      }
      int h4 = guest_cap_start(widCap2);
      if (h4 <= 0 || !SetWindowDisplayAffinity(winOwner3, WDA_MONITOR)) {
        fprintf(stderr, "FAIL: Gate 17 mid-stream affinity start/override failed (h4=%d)\n", h4);
        return 1;
      }
      guest_cap_stop(h4);
      aff = 0;
      if (!GetWindowDisplayAffinity(winOwner3, &aff) || aff != WDA_MONITOR) {
        fprintf(stderr, "FAIL: Gate 17 teardown overwrote embedder affinity (got=0x%lx want=0x%x)\n",
                (unsigned long)aff, WDA_MONITOR);
        return 1;
      }
      guest_detach(widCap2);
      DestroyWindow(winOwner3);

      // 6. Headless texture surface: unregistered _start == 0, registered _start > 0.
      int widTex = guest_attach_tex_mode("CapTex");
      if (widTex <= 0 || pump_until_frame(guest_frames, widTex, 0, 2000) <= 0) {
        fprintf(stderr, "FAIL: Gate 17 texture surface attach failed (widTex=%d)\n", widTex);
        return 1;
      }
      if (guest_cap_start(widTex) != 0) {
        fprintf(stderr, "FAIL: Gate 17 texture surface _start succeeded without owner\n");
        return 1;
      }
      if (guest_set_capture_owner(widTex, (void *)winCap) != 1) {
        fprintf(stderr, "FAIL: Gate 17 texture surface set_capture_owner failed\n");
        return 1;
      }
      int h5 = guest_cap_start(widTex);
      if (h5 <= 0) {
        fprintf(stderr, "FAIL: Gate 17 texture surface _start failed after registering owner\n");
        return 1;
      }
      guest_cap_stop(h5);
      guest_detach(widTex);
      DestroyWindow(winCap);
      DestroyWindow(winM);
      pump_ms(40);
      printf("Gate 17 embed display capture ok (frame=%dx%d, nudged=%d, first_frame_ms=%lu, second_frame_ms=%lu, owner_center=rgba(%d,%d,%d,%d), marker_exposed=rgba(%d,%d,%d,%d), stop/detach/owner-destroy/affinity-preserve/texture all ok)\n",
             got_w, got_h, nudged, (unsigned long)first_frame_ms, (unsigned long)second_frame_ms,
             or_, og_, ob_, oa_, mr_, mg_, mb_, ma_);
    }
  }

  log_gate_ms("17", &gate_t0);
  // Gate 18: WDA_EXCLUDEFROMCAPTURE style matrix (asserts the 3 rows depended on by production code; prints all 10).
  {
#ifndef WS_EX_NOREDIRECTIONBITMAP
#define WS_EX_NOREDIRECTIONBITMAP 0x00200000L
#endif
    typedef LONG(WINAPI *rtl_get_ver_fn)(OSVERSIONINFOW *);
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    rtl_get_ver_fn rtl_ver = ntdll ? (rtl_get_ver_fn)GetProcAddress(ntdll, "RtlGetVersion") : NULL;
    OSVERSIONINFOW vi;
    ZeroMemory(&vi, sizeof vi);
    vi.dwOSVersionInfoSize = (DWORD)sizeof vi;
    if (rtl_ver && rtl_ver(&vi) == 0) {
      printf("Gate 18 affinity: os=%lu.%lu build=%lu\n",
             (unsigned long)vi.dwMajorVersion, (unsigned long)vi.dwMinorVersion, (unsigned long)vi.dwBuildNumber);
    } else {
      printf("Gate 18 affinity: os=unknown\n");
    }
    // Exact 5 bits from packages/host/native/win_overlay.h:mb_win_overlay_ex_style() and
    // initial 3 bits from mb_win_overlay_create_ex_style().
    const DWORD kOverlayEx =
        WS_EX_TOOLWINDOW | WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE;
    const DWORD kOverlayCreateEx = kOverlayEx & ~(DWORD)(WS_EX_LAYERED | WS_EX_TRANSPARENT);
    struct {
      const char *name;
      DWORD ex;
      int do_lwa;
      int do_show;
      int do_add_layered_after; // 1 = overwrite-contrast row; 2 = exact production OR + SWP_FRAMECHANGED sequence
      int must_ok;
    } rows[] = {
      {"plain", 0, 0, 0, 0, 0},
      {"layered", WS_EX_LAYERED, 0, 0, 0, 0},
      // Production dependency: Gate 17 / embedded layered capture owner windows (win_display_capture_stream.cpp:mb_capture_start_ex).
      {"layered+lwa", WS_EX_LAYERED, 1, 0, 0, 1},
      {"layered+transparent+lwa", WS_EX_LAYERED | WS_EX_TRANSPARENT, 1, 0, 0, 0},
      // Production dependency: non-layered WS_EX_NOREDIRECTIONBITMAP creation (packages/host/native/win_overlay.h:mb_win_overlay_create_ex_style).
      {"noredir", WS_EX_NOREDIRECTIONBITMAP, 0, 0, 0, 1},
      {"overlay", kOverlayEx, 0, 0, 0, 0},
      {"overlay+lwa", kOverlayEx, 1, 0, 0, 0},
      {"overlay shown", kOverlayEx, 0, 1, 0, 0},
      {"noredir then layered", WS_EX_NOREDIRECTIONBITMAP, 0, 0, 1, 0},
      // Production dependency: exact overlay create -> exclude -> OR click-through + SWP_FRAMECHANGED sequence
      // (packages/host/native/win_overlay.h:mb_win_overlay_create_ex_style + mb_win_overlay_exclude_then_click_through).
      {"overlay sequence", kOverlayCreateEx, 0, 0, 2, 1},
    };
    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
      HWND h = CreateWindowExW(rows[i].ex, wc.lpszClassName, L"Gate18", WS_POPUP, 0, 0, 64, 64,
                               NULL, NULL, wc.hInstance, NULL);
      if (!h) {
        DWORD cerr = GetLastError();
        printf("Gate 18 affinity: %s create_failed err=%lu\n", rows[i].name, (unsigned long)cerr);
        if (rows[i].must_ok) {
          fprintf(stderr, "FAIL: Gate 18 required row '%s' failed CreateWindowExW (err=%lu)\n",
                  rows[i].name, (unsigned long)cerr);
          return 1;
        }
        continue;
      }
      int lwa_ok = -1;
      DWORD lwa_err = 0;
      if (rows[i].do_lwa) {
        lwa_ok = SetLayeredWindowAttributes(h, 0, 255, LWA_ALPHA) ? 1 : 0;
        if (!lwa_ok) lwa_err = GetLastError();
      }
      if (rows[i].do_show) ShowWindow(h, SW_SHOWNOACTIVATE);
      int ok = SetWindowDisplayAffinity(h, WDA_EXCLUDEFROMCAPTURE) ? 1 : 0;
      DWORD err = ok ? 0 : GetLastError();
      int after_ok = 1;
      if (rows[i].do_add_layered_after == 2) {
        const LONG_PTR click_bits = (LONG_PTR)(WS_EX_LAYERED | WS_EX_TRANSPARENT);
        LONG_PTR cur_ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
        SetLastError(0);
        LONG_PTR prev_ex = SetWindowLongPtrW(h, GWL_EXSTYLE, cur_ex | click_bits);
        DWORD swl_err = GetLastError();
        LONG_PTR after_ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
        SetWindowPos(h, NULL, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        DWORD aff_after = 0;
        int gwa_ok = GetWindowDisplayAffinity(h, &aff_after) ? 1 : 0;
        printf("Gate 18 affinity: %s ok=%d err=%lu swl_prev=0x%llx swl_after=0x%llx swl_err=%lu after_gwa_ok=%d after_aff=0x%lx\n",
               rows[i].name, ok, (unsigned long)err, (unsigned long long)(uintptr_t)prev_ex,
               (unsigned long long)(uintptr_t)after_ex, (unsigned long)swl_err, gwa_ok, (unsigned long)aff_after);
        if ((after_ex & (LONG_PTR)kOverlayEx) != (LONG_PTR)kOverlayEx || !gwa_ok || aff_after != WDA_EXCLUDEFROMCAPTURE) {
          after_ok = 0;
        }
      } else if (rows[i].do_add_layered_after == 1) {
        SetLastError(0);
        LONG_PTR prev_ex = SetWindowLongPtrW(h, GWL_EXSTYLE,
                                             (LONG_PTR)(WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED | WS_EX_TRANSPARENT));
        DWORD swl_err = GetLastError();
        DWORD aff_after = 0;
        int gwa_ok = GetWindowDisplayAffinity(h, &aff_after) ? 1 : 0;
        printf("Gate 18 affinity: %s ok=%d err=%lu swl_prev=0x%llx swl_err=%lu after_gwa_ok=%d after_aff=0x%lx\n",
               rows[i].name, ok, (unsigned long)err, (unsigned long long)(uintptr_t)prev_ex,
               (unsigned long)swl_err, gwa_ok, (unsigned long)aff_after);
        if (!gwa_ok || aff_after != WDA_EXCLUDEFROMCAPTURE) after_ok = 0;
      } else if (rows[i].do_lwa) {
        printf("Gate 18 affinity: %s ok=%d err=%lu lwa_ok=%d lwa_err=%lu\n",
               rows[i].name, ok, (unsigned long)err, lwa_ok, (unsigned long)lwa_err);
      } else {
        printf("Gate 18 affinity: %s ok=%d err=%lu\n", rows[i].name, ok, (unsigned long)err);
      }
      DestroyWindow(h);
      if (rows[i].must_ok && (!ok || !after_ok)) {
        fprintf(stderr, "FAIL: Gate 18 required row '%s' failed (ok=%d after_ok=%d err=%lu)\n",
                rows[i].name, ok, after_ok, (unsigned long)err);
        return 1;
      }
    }

    // Regular click-through transparent window capture-exclusion assertions & raw toggle measurement.
    {
      const DWORD kRegTransEx = WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW;
      const LONG_PTR kClickBits = (LONG_PTR)(WS_EX_LAYERED | WS_EX_TRANSPARENT);

      // 1) clickthrough late exclude (asserted): add WS_EX_LAYERED | WS_EX_TRANSPARENT (no LWA), run shared helper.
      HWND h1 = CreateWindowExW(kRegTransEx, wc.lpszClassName, L"Gate18LateExcl", WS_POPUP, 0, 0, 64, 64,
                                NULL, NULL, wc.hInstance, NULL);
      if (!h1) {
        fprintf(stderr, "FAIL: Gate 18 clickthrough late exclude CreateWindowExW failed (err=%lu)\n",
                (unsigned long)GetLastError());
        return 1;
      }
      {
        LONG_PTR cur1 = GetWindowLongPtrW(h1, GWL_EXSTYLE);
        SetWindowLongPtrW(h1, GWL_EXSTYLE, cur1 | kClickBits);
        SetWindowPos(h1, NULL, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        MbWinCaptureAffinityTrace tr1;
        int ok1 = mb_win_set_exclude_from_capture_retry(h1, 1, 1, 1, NULL, NULL, &tr1);
        LONG_PTR final1 = GetWindowLongPtrW(h1, GWL_EXSTYLE);
        int comp1 = mb_win_capture_complete(&tr1);
        int lost1 = mb_win_capture_style_lost(&tr1);
        printf("Gate 18 affinity: clickthrough late exclude ok=%d accepted=%d complete=%d style_lost=%d direct_ok=%d direct_err=%lu retried=%d retry_ok=%d retry_err=%lu restore_ok=%d readback_ok=%d readback_aff=0x%lx final_ex=0x%llx\n",
               ok1, tr1.accepted, comp1, lost1, tr1.direct_ok, (unsigned long)tr1.direct_err, tr1.retried, tr1.retry_ok,
               (unsigned long)tr1.retry_err, tr1.restore_ok, tr1.readback_ok, (unsigned long)tr1.readback_aff,
               (unsigned long long)(uintptr_t)final1);
        DestroyWindow(h1);
        if (!ok1 || !tr1.accepted || comp1 != 1 || lost1 != 0 || !tr1.readback_ok ||
            tr1.readback_aff != WDA_EXCLUDEFROMCAPTURE || (final1 & kClickBits) != kClickBits) {
          fprintf(stderr, "FAIL: Gate 18 clickthrough late exclude failed (ok=%d comp=%d lost=%d aff=0x%lx final_ex=0x%llx)\n",
                  ok1, comp1, lost1, (unsigned long)tr1.readback_aff, (unsigned long long)(uintptr_t)final1);
          return 1;
        }
      }

      // 2) exclude then toggle (print-only raw OS behavior record on an unshown WS_POPUP window, never ShowWindow):
      //    exclude -> add -> strip -> add, readback each.
      HWND h2 = CreateWindowExW(kRegTransEx, wc.lpszClassName, L"Gate18Toggle", WS_POPUP, 0, 0, 64, 64,
                                NULL, NULL, wc.hInstance, NULL);
      if (h2) {
        int ex_ok = SetWindowDisplayAffinity(h2, WDA_EXCLUDEFROMCAPTURE) ? 1 : 0;
        DWORD ex_err = ex_ok ? 0 : GetLastError();
        DWORD a0 = 0, a1 = 0, a2 = 0, a3 = 0;
        int g0 = GetWindowDisplayAffinity(h2, &a0) ? 1 : 0;
        LONG_PTR c0 = GetWindowLongPtrW(h2, GWL_EXSTYLE);
        SetWindowLongPtrW(h2, GWL_EXSTYLE, c0 | kClickBits);
        SetWindowPos(h2, NULL, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        int g1 = GetWindowDisplayAffinity(h2, &a1) ? 1 : 0;
        LONG_PTR c1 = GetWindowLongPtrW(h2, GWL_EXSTYLE);
        SetWindowLongPtrW(h2, GWL_EXSTYLE, c1 & ~kClickBits);
        SetWindowPos(h2, NULL, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        int g2 = GetWindowDisplayAffinity(h2, &a2) ? 1 : 0;
        LONG_PTR c2 = GetWindowLongPtrW(h2, GWL_EXSTYLE);
        SetWindowLongPtrW(h2, GWL_EXSTYLE, c2 | kClickBits);
        SetWindowPos(h2, NULL, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        int g3 = GetWindowDisplayAffinity(h2, &a3) ? 1 : 0;
        printf("Gate 18 affinity: exclude then toggle excl_ok=%d excl_err=%lu g0=%d a0=0x%lx g1=%d a1=0x%lx g2=%d a2=0x%lx g3=%d a3=0x%lx\n",
               ex_ok, (unsigned long)ex_err, g0, (unsigned long)a0, g1, (unsigned long)a1,
               g2, (unsigned long)a2, g3, (unsigned long)a3);
        DestroyWindow(h2);
      } else {
        printf("Gate 18 affinity: exclude then toggle create_failed err=%lu\n", (unsigned long)GetLastError());
      }

      // 3) clickthrough let in (asserted): already excluded + click-through -> WDA_NONE via shared helper.
      HWND h3 = CreateWindowExW(kRegTransEx, wc.lpszClassName, L"Gate18LetIn", WS_POPUP, 0, 0, 64, 64,
                                NULL, NULL, wc.hInstance, NULL);
      if (!h3) {
        fprintf(stderr, "FAIL: Gate 18 clickthrough let in CreateWindowExW failed (err=%lu)\n",
                (unsigned long)GetLastError());
        return 1;
      }
      {
        int setup_ok = SetWindowDisplayAffinity(h3, WDA_EXCLUDEFROMCAPTURE) ? 1 : 0;
        LONG_PTR cur3 = GetWindowLongPtrW(h3, GWL_EXSTYLE);
        SetWindowLongPtrW(h3, GWL_EXSTYLE, cur3 | kClickBits);
        SetWindowPos(h3, NULL, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        MbWinCaptureAffinityTrace tr3;
        int ok3 = mb_win_set_exclude_from_capture_retry(h3, 0, 1, 1, NULL, NULL, &tr3);
        LONG_PTR final3 = GetWindowLongPtrW(h3, GWL_EXSTYLE);
        int comp3 = mb_win_capture_complete(&tr3);
        int lost3 = mb_win_capture_style_lost(&tr3);
        printf("Gate 18 affinity: clickthrough let in setup_ok=%d ok=%d accepted=%d complete=%d style_lost=%d direct_ok=%d direct_err=%lu retried=%d retry_ok=%d retry_err=%lu restore_ok=%d readback_ok=%d readback_aff=0x%lx final_ex=0x%llx\n",
               setup_ok, ok3, tr3.accepted, comp3, lost3, tr3.direct_ok, (unsigned long)tr3.direct_err, tr3.retried, tr3.retry_ok,
               (unsigned long)tr3.retry_err, tr3.restore_ok, tr3.readback_ok, (unsigned long)tr3.readback_aff,
               (unsigned long long)(uintptr_t)final3);
        DestroyWindow(h3);
        if (!setup_ok || !ok3 || !tr3.accepted || comp3 != 1 || lost3 != 0 || !tr3.readback_ok ||
            tr3.readback_aff != WDA_NONE || (final3 & kClickBits) != kClickBits) {
          fprintf(stderr, "FAIL: Gate 18 clickthrough let in failed (setup=%d ok=%d comp=%d lost=%d aff=0x%lx final_ex=0x%llx)\n",
                  setup_ok, ok3, comp3, lost3, (unsigned long)tr3.readback_aff, (unsigned long long)(uintptr_t)final3);
          return 1;
        }
      }

      // 4) exclude toggle realign (asserted): simulates production win_apply_ignores_mouse re-alignment across toggles:
      // exclude -> add bits -> strip bits -> realign (0x11) -> add bits (0x11) -> strip bits -> realign (0x11).
      HWND h4 = CreateWindowExW(kRegTransEx, wc.lpszClassName, L"Gate18Realign", WS_POPUP, 0, 0, 64, 64,
                                NULL, NULL, wc.hInstance, NULL);
      if (!h4) {
        fprintf(stderr, "FAIL: Gate 18 exclude toggle realign CreateWindowExW failed (err=%lu)\n",
                (unsigned long)GetLastError());
        return 1;
      }
      {
        int ex4 = SetWindowDisplayAffinity(h4, WDA_EXCLUDEFROMCAPTURE) ? 1 : 0;
        LONG_PTR s0 = GetWindowLongPtrW(h4, GWL_EXSTYLE);
        SetWindowLongPtrW(h4, GWL_EXSTYLE, s0 | kClickBits);
        SetWindowPos(h4, NULL, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        LONG_PTR s1 = GetWindowLongPtrW(h4, GWL_EXSTYLE);
        SetWindowLongPtrW(h4, GWL_EXSTYLE, s1 & ~kClickBits);
        SetWindowPos(h4, NULL, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        MbWinCaptureAffinityTrace trA, trB;
        int okA = mb_win_set_exclude_from_capture_retry(h4, 1, 1, 0, NULL, NULL, &trA);
        DWORD ra1 = 0, ra2 = 0, ra3 = 0;
        int gr1 = GetWindowDisplayAffinity(h4, &ra1) ? 1 : 0;
        LONG_PTR s2 = GetWindowLongPtrW(h4, GWL_EXSTYLE);
        SetWindowLongPtrW(h4, GWL_EXSTYLE, s2 | kClickBits);
        SetWindowPos(h4, NULL, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        int gr2 = GetWindowDisplayAffinity(h4, &ra2) ? 1 : 0;
        LONG_PTR s3 = GetWindowLongPtrW(h4, GWL_EXSTYLE);
        SetWindowLongPtrW(h4, GWL_EXSTYLE, s3 & ~kClickBits);
        SetWindowPos(h4, NULL, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        int okB = mb_win_set_exclude_from_capture_retry(h4, 1, 1, 0, NULL, NULL, &trB);
        int gr3 = GetWindowDisplayAffinity(h4, &ra3) ? 1 : 0;
        printf("Gate 18 affinity: exclude toggle realign excl=%d okA=%d ra1=0x%lx ra2=0x%lx okB=%d ra3=0x%lx\n",
               ex4, okA, (unsigned long)ra1, (unsigned long)ra2, okB, (unsigned long)ra3);
        DestroyWindow(h4);
        if (!ex4 || !okA || !gr1 || ra1 != WDA_EXCLUDEFROMCAPTURE ||
            !gr2 || ra2 != WDA_EXCLUDEFROMCAPTURE ||
            !okB || !gr3 || ra3 != WDA_EXCLUDEFROMCAPTURE) {
          fprintf(stderr, "FAIL: Gate 18 exclude toggle realign failed (ex=%d okA=%d ra1=0x%lx ra2=0x%lx okB=%d ra3=0x%lx)\n",
                  ex4, okA, (unsigned long)ra1, (unsigned long)ra2, okB, (unsigned long)ra3);
          return 1;
        }
      }

      // 5) direct refused without retry + restore callback intentionally fails to restore (asserted on retry path):
      //    first checks allow_strip_retry=0 reports refused_at="direct" and refused_err==direct_err;
      //    then helper returns 1 (accepted), retried == 1, restore_ok == 0, style_lost == 1, complete == 0,
      //    click_bits_after == 0, refused_at == NULL, and click-through bits remain cleared.
      HWND h5 = CreateWindowExW(kRegTransEx, wc.lpszClassName, L"Gate18RestoreFail", WS_POPUP, 0, 0, 64, 64,
                                NULL, NULL, wc.hInstance, NULL);
      if (!h5) {
        fprintf(stderr, "FAIL: Gate 18 restore fail CreateWindowExW failed (err=%lu)\n",
                (unsigned long)GetLastError());
        return 1;
      }
      {
        LONG_PTR cur5 = GetWindowLongPtrW(h5, GWL_EXSTYLE);
        SetWindowLongPtrW(h5, GWL_EXSTYLE, cur5 | kClickBits);
        SetWindowPos(h5, NULL, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        MbWinCaptureAffinityTrace tr5_nr;
        int ok5_nr = mb_win_set_exclude_from_capture_retry(h5, 1, 0, 1, NULL, NULL, &tr5_nr);
        int comp5_nr = mb_win_capture_complete(&tr5_nr);
        int lost5_nr = mb_win_capture_style_lost(&tr5_nr);
        printf("Gate 18 affinity: direct refused ok=%d accepted=%d complete=%d style_lost=%d direct_err=%lu refused_at=%s refused_err=%lu\n",
               ok5_nr, tr5_nr.accepted, comp5_nr, lost5_nr, (unsigned long)tr5_nr.direct_err,
               tr5_nr.refused_at ? tr5_nr.refused_at : "(null)", (unsigned long)tr5_nr.refused_err);
        if (ok5_nr != 0 || tr5_nr.accepted != 0 || comp5_nr != 0 || lost5_nr != 0 ||
            !tr5_nr.refused_at || strcmp(tr5_nr.refused_at, "direct") != 0 ||
            tr5_nr.refused_err != tr5_nr.direct_err) {
          DestroyWindow(h5);
          fprintf(stderr, "FAIL: Gate 18 direct refused mismatch (ok=%d refused_at=%s refused_err=%lu direct_err=%lu)\n",
                  ok5_nr, tr5_nr.refused_at ? tr5_nr.refused_at : "(null)",
                  (unsigned long)tr5_nr.refused_err, (unsigned long)tr5_nr.direct_err);
          return 1;
        }
        MbWinCaptureAffinityTrace tr5;
        int ok5 = mb_win_set_exclude_from_capture_retry(h5, 1, 1, 1, gate18_restore_noop, h5, &tr5);
        LONG_PTR final5 = GetWindowLongPtrW(h5, GWL_EXSTYLE);
        int comp5 = mb_win_capture_complete(&tr5);
        int lost5 = mb_win_capture_style_lost(&tr5);
        printf("Gate 18 affinity: restore fail ok=%d accepted=%d complete=%d style_lost=%d direct_ok=%d retried=%d retry_ok=%d restore_ok=%d click_bits_after=0x%x readback_ok=%d readback_aff=0x%lx final_ex=0x%llx\n",
               ok5, tr5.accepted, comp5, lost5, tr5.direct_ok, tr5.retried, tr5.retry_ok, tr5.restore_ok,
               (unsigned)tr5.click_bits_after, tr5.readback_ok, (unsigned long)tr5.readback_aff,
               (unsigned long long)(uintptr_t)final5);
        DestroyWindow(h5);
        if (ok5 != 1 || tr5.accepted != 1 || tr5.retried != 1 || tr5.restore_ok != 0 ||
            lost5 != 1 || comp5 != 0 || tr5.click_bits_after != 0 || tr5.refused_at != NULL ||
            (final5 & kClickBits) != 0) {
          fprintf(stderr, "FAIL: Gate 18 restore fail mismatch (ok=%d accepted=%d retried=%d restore_ok=%d lost=%d comp=%d after=0x%x refused_at=%s final_ex=0x%llx)\n",
                  ok5, tr5.accepted, tr5.retried, tr5.restore_ok, lost5, comp5, (unsigned)tr5.click_bits_after,
                  tr5.refused_at ? tr5.refused_at : "(null)", (unsigned long long)(uintptr_t)final5);
          return 1;
        }
      }

      // 6) restore callback restores click-through bits and verifies (asserted on retry path):
      //    helper returns 1, retried == 1, restore_ok == 1, style_lost == 0, complete == 1, and click-through bits are back.
      HWND h6 = CreateWindowExW(kRegTransEx, wc.lpszClassName, L"Gate18RestoreOk", WS_POPUP, 0, 0, 64, 64,
                                NULL, NULL, wc.hInstance, NULL);
      if (!h6) {
        fprintf(stderr, "FAIL: Gate 18 restore ok CreateWindowExW failed (err=%lu)\n",
                (unsigned long)GetLastError());
        return 1;
      }
      {
        LONG_PTR cur6 = GetWindowLongPtrW(h6, GWL_EXSTYLE);
        SetWindowLongPtrW(h6, GWL_EXSTYLE, cur6 | kClickBits);
        SetWindowPos(h6, NULL, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        MbWinCaptureAffinityTrace tr6;
        int ok6 = mb_win_set_exclude_from_capture_retry(h6, 1, 1, 1, gate18_restore_click_bits, h6, &tr6);
        LONG_PTR final6 = GetWindowLongPtrW(h6, GWL_EXSTYLE);
        int comp6 = mb_win_capture_complete(&tr6);
        int lost6 = mb_win_capture_style_lost(&tr6);
        printf("Gate 18 affinity: restore ok ok=%d accepted=%d complete=%d style_lost=%d direct_ok=%d retried=%d retry_ok=%d restore_ok=%d click_bits_after=0x%x readback_ok=%d readback_aff=0x%lx final_ex=0x%llx\n",
               ok6, tr6.accepted, comp6, lost6, tr6.direct_ok, tr6.retried, tr6.retry_ok, tr6.restore_ok,
               (unsigned)tr6.click_bits_after, tr6.readback_ok, (unsigned long)tr6.readback_aff,
               (unsigned long long)(uintptr_t)final6);
        DestroyWindow(h6);
        if (ok6 != 1 || tr6.accepted != 1 || tr6.retried != 1 || tr6.restore_ok != 1 ||
            lost6 != 0 || comp6 != 1 || tr6.click_bits_after != (int)kClickBits ||
            (final6 & kClickBits) != kClickBits) {
          fprintf(stderr, "FAIL: Gate 18 restore ok mismatch (ok=%d accepted=%d retried=%d restore_ok=%d lost=%d comp=%d after=0x%x final_ex=0x%llx)\n",
                  ok6, tr6.accepted, tr6.retried, tr6.restore_ok, lost6, comp6, (unsigned)tr6.click_bits_after,
                  (unsigned long long)(uintptr_t)final6);
          return 1;
        }
      }

      // 7) force_set=0 vs force_set=1 on an already-excluded window (asserted):
      //    force_set=0 short-circuits via read-back (already_ok=1, direct_ok=0);
      //    force_set=1 bypasses the shortcut and calls SetWindowDisplayAffinity (already_ok=0, direct_ok=1).
      HWND h7 = CreateWindowExW(kRegTransEx, wc.lpszClassName, L"Gate18ForceSet", WS_POPUP, 0, 0, 64, 64,
                                NULL, NULL, wc.hInstance, NULL);
      if (!h7) {
        fprintf(stderr, "FAIL: Gate 18 force_set CreateWindowExW failed (err=%lu)\n",
                (unsigned long)GetLastError());
        return 1;
      }
      {
        int setup7 = SetWindowDisplayAffinity(h7, WDA_EXCLUDEFROMCAPTURE) ? 1 : 0;
        MbWinCaptureAffinityTrace tr7a, tr7b;
        int ok7a = mb_win_set_exclude_from_capture_retry(h7, 1, 1, 0, NULL, NULL, &tr7a);
        int ok7b = mb_win_set_exclude_from_capture_retry(h7, 1, 1, 1, NULL, NULL, &tr7b);
        int comp7a = mb_win_capture_complete(&tr7a);
        int comp7b = mb_win_capture_complete(&tr7b);
        printf("Gate 18 affinity: force_set setup_ok=%d ok0=%d complete=%d already0=%d direct0=%d ok1=%d complete1=%d already1=%d direct1=%d\n",
               setup7, ok7a, comp7a, tr7a.already_ok, tr7a.direct_ok, ok7b, comp7b, tr7b.already_ok, tr7b.direct_ok);
        DestroyWindow(h7);
        if (!setup7 || ok7a != 1 || comp7a != 1 || tr7a.already_ok != 1 || tr7a.direct_ok != 0 ||
            ok7b != 1 || comp7b != 1 || tr7b.already_ok != 0 || tr7b.direct_ok != 1) {
          fprintf(stderr, "FAIL: Gate 18 force_set mismatch (setup=%d ok0=%d c0=%d a0=%d d0=%d ok1=%d c1=%d a1=%d d1=%d)\n",
                  setup7, ok7a, comp7a, tr7a.already_ok, tr7a.direct_ok, ok7b, comp7b, tr7b.already_ok, tr7b.direct_ok);
          return 1;
        }
      }
    }
  }

  log_gate_ms("18", &gate_t0);
  // Gate 19: Capture stream -> TextureWarp -> displayed on a second top-level surface (clear_bg=true).
  if (!gate12_dcs) {
    printf("Gate 19 capture->warp->surface skipped (WGC unavailable)\n");
  } else {
    MONITORINFO mi;
    ZeroMemory(&mi, sizeof mi);
    mi.cbSize = (DWORD)sizeof mi;
    HMONITOR mon0 = MonitorFromWindow(winA, MONITOR_DEFAULTTONEAREST);
    if (!mon0 || !GetMonitorInfoW(mon0, &mi)) {
      fprintf(stderr, "FAIL: Gate 19 GetMonitorInfoW failed\n");
      return 1;
    }
    int mon_w = (int)(mi.rcMonitor.right - mi.rcMonitor.left);
    int mon_h = (int)(mi.rcMonitor.bottom - mi.rcMonitor.top);
    int mx = mi.rcMonitor.left + 64, my = mi.rcMonitor.top + 64, mw = 280, mh = 180;
    int ox = mx, oy = my, ow = 140, oh = 180;
    int dx = mx + 420, dy = my, dw = 280, dh = 220;
    g_cap_marker_color = RGB(0, 255, 0);
    HWND winM19 = CreateWindowExW(WS_EX_TOPMOST, L"InvarCapMarkerWin", L"CapWarpMarker", WS_POPUP | WS_VISIBLE,
                                  mx, my, mw, mh, NULL, NULL, wc.hInstance, NULL);
    HWND winCap19 = CreateWindowExW(WS_EX_TOPMOST | WS_EX_LAYERED, wc.lpszClassName, L"CapWarpOwner", WS_POPUP | WS_VISIBLE,
                                    ox, oy, ow, oh, NULL, NULL, wc.hInstance, NULL);
    HWND winDisp19 = CreateWindowExW(WS_EX_TOPMOST, wc.lpszClassName, L"CapWarpDisp", WS_POPUP | WS_VISIBLE,
                                     dx, dy, dw, dh, NULL, NULL, wc.hInstance, NULL);
    if (winCap19) SetLayeredWindowAttributes(winCap19, 0, 255, LWA_ALPHA);
    if (!winM19 || !winCap19 || !winDisp19) {
      fprintf(stderr, "FAIL: Gate 19 window creation failed\n");
      return 1;
    }
    if (dwm_set_attr) {
      BOOL disable_trans = TRUE;
      dwm_set_attr(winM19, HOST_DWMWA_TRANSITIONS_FORCEDISABLED, &disable_trans, sizeof disable_trans);
      dwm_set_attr(winCap19, HOST_DWMWA_TRANSITIONS_FORCEDISABLED, &disable_trans, sizeof disable_trans);
      dwm_set_attr(winDisp19, HOST_DWMWA_TRANSITIONS_FORCEDISABLED, &disable_trans, sizeof disable_trans);
    }
    SetWindowPos(winM19, HWND_TOPMOST, mx, my, mw, mh, SWP_SHOWWINDOW | SWP_NOACTIVATE);
    SetWindowPos(winCap19, HWND_TOPMOST, ox, oy, ow, oh, SWP_SHOWWINDOW | SWP_NOACTIVATE);
    SetWindowPos(winDisp19, HWND_TOPMOST, dx, dy, dw, dh, SWP_SHOWWINDOW | SWP_NOACTIVATE);
    InvalidateRect(winM19, NULL, TRUE);
    UpdateWindow(winM19);
    int widCap19 = guest_attach((void *)winCap19, "CapChild19", 0);
    int widDisp19 = guest_attach((void *)winDisp19, "CapWarpDst", 1);
    if (widCap19 <= 0 || widDisp19 <= 0 ||
        pump_until_frame(guest_frames, widCap19, 0, 2000) <= 0 ||
        pump_until_frame(guest_frames, widDisp19, 0, 2000) <= 0) {
      fprintf(stderr, "FAIL: Gate 19 attach/initial frame failed (cap=%d disp=%d)\n", widCap19, widDisp19);
      return 1;
    }
    if (guest_set_capture_owner(widCap19, (void *)winCap19) != 1) {
      fprintf(stderr, "FAIL: Gate 19 set_capture_owner failed\n");
      return 1;
    }
    int mx_px = (mx - mi.rcMonitor.left) + ow + (mw - ow) / 2;
    int my_px = (my - mi.rcMonitor.top) + mh / 2;
    int wx = mx_px * 256 / mon_w;
    int wy = my_px * 192 / mon_h;
    int wx_shift = wx + 64;
    int s_id_x = (dx - mi.rcMonitor.left) + wx;
    int s_shift_x = (dx - mi.rcMonitor.left) + wx_shift;
    int s_y = (dy - mi.rcMonitor.top) + wy;

    guest_cap_reset();
    int h19 = guest_cap_start(widCap19);
    if (h19 <= 0) {
      fprintf(stderr, "FAIL: Gate 19 guest_cap_start returned %d\n", h19);
      return 1;
    }
    DWORD dl = GetTickCount() + 3000;
    while ((LONG)(dl - GetTickCount()) > 0 && !g_quit_seen) {
      guest_tick();
      pump_ms(20);
      if (guest_cap_ok_frames() > 0 || guest_cap_end_count() > 0) break;
    }
    if (guest_cap_ok_frames() == 0 && guest_cap_end_count() == 0) {
      InvalidateRect(winM19, NULL, TRUE);
      UpdateWindow(winM19);
      dl = GetTickCount() + 2000;
      while ((LONG)(dl - GetTickCount()) > 0 && !g_quit_seen) {
        guest_tick();
        pump_ms(20);
        if (guest_cap_ok_frames() > 0 || guest_cap_end_count() > 0) break;
      }
    }
    if (guest_cap_ok_frames() <= 0) {
      fprintf(stderr, "FAIL: Gate 19 first capture frame timeout (ends=%d)\n", guest_cap_end_count());
      return 1;
    }

    // Identity warp: marker position is green and display surface frames advance.
    int f_before = guest_frames(widDisp19);
    int id_r = -1, id_g = -1, id_b = -1, id_ok = 0;
    dl = GetTickCount() + 3000;
    while ((LONG)(dl - GetTickCount()) > 0 && !g_quit_seen) {
      if (guest_cap_warp_set(widDisp19, widCap19, 0) == 1) {
        pump_until_frame(guest_frames, widDisp19, guest_frames(widDisp19), 500);
        id_r = guest_warp_read_px(widDisp19, wx, wy, 0);
        id_g = guest_warp_read_px(widDisp19, wx, wy, 1);
        id_b = guest_warp_read_px(widDisp19, wx, wy, 2);
        if (id_g > 200 && id_r >= 0 && id_r < 60 && id_b >= 0 && id_b < 60) { id_ok = 1; break; }
      }
      guest_tick();
      pump_ms(20);
    }
    int f_id = guest_frames(widDisp19);
    if (!id_ok || f_id <= f_before) {
      fprintf(stderr, "FAIL: Gate 19 identity warp failed (rgb=(%d,%d,%d) frames %d->%d)\n",
              id_r, id_g, id_b, f_before, f_id);
      return 1;
    }

    // On-screen check before the shift, both points read in one pass: S_id is green (surface B's identity frame is on
    // screen: B's texel (wx,wy) samples the marker), and S_shift is readable and not green.
    if (dwm_flush) dwm_flush();
    int si_r = -1, si_g = -1, si_b = -1;
    int sb_r = -1, sb_g = -1, sb_b = -1, sb_ok = 0;
    dl = GetTickCount() + 3000;
    while ((LONG)(dl - GetTickCount()) > 0 && !g_quit_seen) {
      si_r = guest_cap_read_px(widCap19, s_id_x, s_y, 0);
      si_g = guest_cap_read_px(widCap19, s_id_x, s_y, 1);
      si_b = guest_cap_read_px(widCap19, s_id_x, s_y, 2);
      sb_r = guest_cap_read_px(widCap19, s_shift_x, s_y, 0);
      sb_g = guest_cap_read_px(widCap19, s_shift_x, s_y, 1);
      sb_b = guest_cap_read_px(widCap19, s_shift_x, s_y, 2);
      if (si_g > 200 && si_r >= 0 && si_r < 60 && si_b >= 0 && si_b < 60 &&
          sb_r >= 0 && sb_g >= 0 && sb_b >= 0 && !(sb_g > 200 && sb_r < 60 && sb_b < 60)) {
        sb_ok = 1;
        break;
      }
      guest_tick();
      pump_ms(20);
    }
    if (!sb_ok) {
      fprintf(stderr, "FAIL: Gate 19 screen-before check failed: id at (%d,%d) rgb=(%d,%d,%d), shift at (%d,%d) rgb=(%d,%d,%d) caps=%d framesB=%d\n",
              s_id_x, s_y, si_r, si_g, si_b, s_shift_x, s_y, sb_r, sb_g, sb_b, guest_cap_ok_frames(), guest_frames(widDisp19));
      return 1;
    }

    // Shifted warp (du=-0.25 -> 1/4 right = +64px): shifted pos is green, original pos differs clearly.
    if (guest_cap_warp_set(widDisp19, widCap19, 1) != 1) {
      fprintf(stderr, "FAIL: Gate 19 shifted cap_warp_set returned failure\n");
      return 1;
    }
    int f_sh = pump_until_frame(guest_frames, widDisp19, f_id, 2000);
    int sh_r = guest_warp_read_px(widDisp19, wx_shift, wy, 0);
    int sh_g = guest_warp_read_px(widDisp19, wx_shift, wy, 1);
    int sh_b = guest_warp_read_px(widDisp19, wx_shift, wy, 2);
    int vac_r = guest_warp_read_px(widDisp19, wx, wy, 0);
    int vac_g = guest_warp_read_px(widDisp19, wx, wy, 1);
    int vac_b = guest_warp_read_px(widDisp19, wx, wy, 2);
    int vac_dr = sh_r - vac_r; if (vac_dr < 0) vac_dr = -vac_dr;
    int vac_dg = sh_g - vac_g; if (vac_dg < 0) vac_dg = -vac_dg;
    int vac_db = sh_b - vac_b; if (vac_db < 0) vac_db = -vac_db;
    int vac_diff = vac_dr + vac_dg + vac_db;
    if (f_sh <= f_id ||
        !(sh_g > 200 && sh_r >= 0 && sh_r < 60 && sh_b >= 0 && sh_b < 60) ||
        vac_r < 0 || vac_g < 0 || vac_b < 0 || vac_diff <= 120) {
      fprintf(stderr, "FAIL: Gate 19 shifted warp failed (frames %d->%d shift=(%d,%d,%d) orig=(%d,%d,%d) diff=%d)\n",
              f_id, f_sh, sh_r, sh_g, sh_b, vac_r, vac_g, vac_b, vac_diff);
      return 1;
    }

    // On-screen check after shift: without calling guest_cap_warp_set again, S_shift on screen must turn green.
    if (dwm_flush) dwm_flush();
    int ss_r = -1, ss_g = -1, ss_b = -1, ss_ok = 0;
    dl = GetTickCount() + 3000;
    while ((LONG)(dl - GetTickCount()) > 0 && !g_quit_seen) {
      ss_r = guest_cap_read_px(widCap19, s_shift_x, s_y, 0);
      ss_g = guest_cap_read_px(widCap19, s_shift_x, s_y, 1);
      ss_b = guest_cap_read_px(widCap19, s_shift_x, s_y, 2);
      if (ss_g > 200 && ss_r >= 0 && ss_r < 60 && ss_b >= 0 && ss_b < 60) {
        ss_ok = 1;
        break;
      }
      guest_tick();
      pump_ms(20);
    }
    if (!ss_ok) {
      fprintf(stderr, "FAIL: Gate 19 screen-shift check failed at (%d,%d) rgb=(%d,%d,%d) caps=%d framesB=%d\n",
              s_shift_x, s_y, ss_r, ss_g, ss_b, guest_cap_ok_frames(), guest_frames(widDisp19));
      return 1;
    }

    // Live color update: switch marker green -> blue, verify warp output follows.
    int caps_before_blue = guest_cap_ok_frames();
    g_cap_marker_color = RGB(0, 0, 255);
    InvalidateRect(winM19, NULL, TRUE);
    UpdateWindow(winM19);
    if (dwm_flush) dwm_flush();
    int bl_r = -1, bl_g = -1, bl_b = -1, bl_ok = 0;
    dl = GetTickCount() + 3000;
    while ((LONG)(dl - GetTickCount()) > 0 && !g_quit_seen) {
      guest_tick();
      pump_ms(20);
      if (guest_cap_ok_frames() > caps_before_blue && guest_cap_warp_set(widDisp19, widCap19, 0) == 1) {
        pump_until_frame(guest_frames, widDisp19, guest_frames(widDisp19), 500);
        bl_r = guest_warp_read_px(widDisp19, wx, wy, 0);
        bl_g = guest_warp_read_px(widDisp19, wx, wy, 1);
        bl_b = guest_warp_read_px(widDisp19, wx, wy, 2);
        if (bl_b > 200 && bl_r >= 0 && bl_r < 60 && bl_g >= 0 && bl_g < 60) { bl_ok = 1; break; }
      }
    }
    int f_bl = guest_frames(widDisp19);
    if (!bl_ok || f_bl <= f_sh) {
      fprintf(stderr, "FAIL: Gate 19 live color change failed (rgb=(%d,%d,%d) frames %d->%d)\n",
              bl_r, bl_g, bl_b, f_sh, f_bl);
      return 1;
    }

    // On-screen check after blue update: S_id on screen must turn blue.
    if (dwm_flush) dwm_flush();
    int sbl_r = -1, sbl_g = -1, sbl_b = -1, sbl_ok = 0;
    dl = GetTickCount() + 3000;
    while ((LONG)(dl - GetTickCount()) > 0 && !g_quit_seen) {
      sbl_r = guest_cap_read_px(widCap19, s_id_x, s_y, 0);
      sbl_g = guest_cap_read_px(widCap19, s_id_x, s_y, 1);
      sbl_b = guest_cap_read_px(widCap19, s_id_x, s_y, 2);
      if (sbl_b > 200 && sbl_r >= 0 && sbl_r < 60 && sbl_g >= 0 && sbl_g < 60) {
        sbl_ok = 1;
        break;
      }
      guest_tick();
      pump_ms(20);
    }
    int caps_end19 = guest_cap_ok_frames();
    int frames_end19 = guest_frames(widDisp19);
    guest_cap_stop(h19);
    guest_detach(widDisp19);
    guest_detach(widCap19);
    DestroyWindow(winDisp19);
    DestroyWindow(winCap19);
    DestroyWindow(winM19);
    pump_ms(40);
    if (!sbl_ok) {
      fprintf(stderr, "FAIL: Gate 19 screen-blue check failed at (%d,%d) rgb=(%d,%d,%d) caps=%d framesB=%d\n",
              s_id_x, s_y, sbl_r, sbl_g, sbl_b, caps_end19, frames_end19);
      return 1;
    }
    printf("Gate 19 capture->warp->surface ok (clear_bg=1 id=(%d,%d,%d) shift=(%d,%d,%d) orig=(%d,%d,%d) blue=(%d,%d,%d) screen_id=(%d,%d,%d) screen_before=(%d,%d,%d) screen_shift=(%d,%d,%d) screen_blue=(%d,%d,%d) frames=%d->%d)\n",
           id_r, id_g, id_b, sh_r, sh_g, sh_b, vac_r, vac_g, vac_b, bl_r, bl_g, bl_b,
           si_r, si_g, si_b, sb_r, sb_g, sb_b, ss_r, ss_g, ss_b, sbl_r, sbl_g, sbl_b, f_before, frames_end19);
  }

  log_gate_ms("19", &gate_t0);
  // Gate 20: Cross-surface FrameSnapshot -> TextureSource::of_snapshot -> TextureWarp on surface B.
  {
    int widSA = guest_attach((void *)winA, "SnapSrcA", 0);
    int widSB = guest_attach((void *)winB, "SnapDstB", 0);
    if (widSA <= 0 || widSB <= 0 ||
        pump_until_frame(guest_frames, widSA, 0, 2000) <= 0 ||
        pump_until_frame(guest_frames, widSB, 0, 2000) <= 0) {
      fprintf(stderr, "FAIL: Gate 20 attach/initial frame failed (A=%d B=%d)\n", widSA, widSB);
      return 1;
    }
    int st20 = guest_cross_status(widSB);
    if (st20 != 0xf) {
      pump_until_frame(guest_frames, widSB, guest_frames(widSB), 2000);
      st20 = guest_cross_status(widSB);
    }
    int lr = guest_warp_read_px(widSB, 32, 32, 0), lg = guest_warp_read_px(widSB, 32, 32, 1), lb = guest_warp_read_px(widSB, 32, 32, 2);
    int rr = guest_warp_read_px(widSB, 96, 32, 0), rg = guest_warp_read_px(widSB, 96, 32, 1), rb = guest_warp_read_px(widSB, 96, 32, 2);
    guest_detach(widSB);
    guest_detach(widSA);
    pump_ms(40);
    if (st20 != 0xf || !(lr > 200 && lg >= 0 && lg < 60 && lb >= 0 && lb < 60) ||
        !(rg > 180 && rr >= 0 && rr < 60 && rb >= 0 && rb < 60)) {
      fprintf(stderr, "FAIL: Gate 20 snapshot cross-surface warp failed (status=0x%x L=(%d,%d,%d) R=(%d,%d,%d))\n",
              st20, lr, lg, lb, rr, rg, rb);
      return 1;
    }
    printf("Gate 20 snapshot cross-surface TextureWarp ok (status=0x%x L=(%d,%d,%d) R=(%d,%d,%d))\n",
           st20, lr, lg, lb, rr, rg, rb);
  }

  log_gate_ms("20", &gate_t0);
  // Gate 21: Effect::warp on an embedded surface (left-red/right-green shifted right by 1/4).
  {
    int widEW = guest_attach((void *)winA, "EffectWarp", 0);
    if (widEW <= 0 || pump_until_frame(guest_frames, widEW, 0, 2000) <= 0) {
      fprintf(stderr, "FAIL: Gate 21 attach/initial frame failed (widEW=%d)\n", widEW);
      return 1;
    }
    pump_until_frame(guest_frames, widEW, guest_frames(widEW), 2000);
    int act21 = guest_effect_active(widEW);
    // Coordinates are permille [0, 1000) of the effect layer's physical size.
    int sr = guest_effect_read_px(widEW, 625, 500, 0), sg = guest_effect_read_px(widEW, 625, 500, 1), sb = guest_effect_read_px(widEW, 625, 500, 2);
    int rr = guest_effect_read_px(widEW, 875, 500, 0), rg = guest_effect_read_px(widEW, 875, 500, 1), rb = guest_effect_read_px(widEW, 875, 500, 2);
    guest_detach(widEW);
    pump_ms(40);
    if (act21 != 1 || !(sr > 200 && sg >= 0 && sg < 60 && sb >= 0 && sb < 60) ||
        !(rg > 180 && rr >= 0 && rr < 60 && rb >= 0 && rb < 60)) {
      fprintf(stderr, "FAIL: Gate 21 Effect::warp failed (active=%d shifted625=(%d,%d,%d) right875=(%d,%d,%d))\n",
              act21, sr, sg, sb, rr, rg, rb);
      return 1;
    }
    printf("Gate 21 Effect::warp ok (active=%d shifted625=(%d,%d,%d) right875=(%d,%d,%d))\n",
           act21, sr, sg, sb, rr, rg, rb);
  }

  log_gate_ms("21", &gate_t0);
  // Gate 22: Embedder shared-texture import (adapter-aligned producer + display readback +
  // nested message-loop regression + out-of-guard fallback timer + revoke bypass).
  {
    DWORD g22_t0 = GetTickCount();
    void *invar_dev22 = get_render_device();
    if (!invar_dev22) {
      fprintf(stderr, "FAIL: Gate 22 mb_render_device() returned NULL\n");
      return 1;
    }
    MbWinImportProducer *prod22 = mb_win_import_producer_create(invar_dev22);
    MbWinImportTex *tex22a = prod22 ? mb_win_import_tex_create(prod22, 64, 64) : NULL;
    MbWinImportTex *tex22b = prod22 ? mb_win_import_tex_create(prod22, 64, 64) : NULL;
    if (!prod22 || !tex22a || !tex22b ||
        !mb_win_import_tex_fill_rgba(prod22, tex22a, 220, 40, 30, 255) ||
        !mb_win_import_tex_fill_rgba(prod22, tex22b, 30, 200, 40, 255)) {
      fprintf(stderr, "FAIL: Gate 22 D3D11 producer fixture setup failed\n");
      return 1;
    }
    if (import_offer(7001, mb_win_import_tex_handle(tex22a)) != 1 ||
        import_offer(7002, mb_win_import_tex_handle(tex22b)) != 1) {
      fprintf(stderr, "FAIL: Gate 22 mb_embed_import_offer failed\n");
      return 1;
    }

    // Part 1: Direct ShaderTarget display + single-pixel readback + start-before-callback order.
    SetWindowPos(winA, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    int wid22 = guest_attach((void *)winA, "ImportDemo", 0);
    HWND child22 = wid22 > 0 ? (HWND)guest_view(wid22) : NULL;
    if (wid22 <= 0 || !child22 || pump_until_frame(guest_frames, wid22, 0, 2000) <= 0) {
      fprintf(stderr, "FAIL: Gate 22 ImportDemo attach/initial frame failed (wid=%d)\n", wid22);
      return 1;
    }
    int acc1 = guest_import_start(wid22, 7001, 64, 64);
    int early1 = guest_import_a_early();
    if (acc1 != 1 || early1 != 0) {
      fprintf(stderr, "FAIL: Gate 22 import_start failed or fired synchronously (acc=%d early=%d)\n", acc1, early1);
      return 1;
    }
    DWORD dl22 = GetTickCount() + 2000;
    while ((LONG)(dl22 - GetTickCount()) > 0 && !g_quit_seen && guest_import_a_done() == 0) {
      pump_ms(10);
    }
    if (guest_import_a_done() != 1 || guest_import_a_ok() != 1) {
      fprintf(stderr, "FAIL: Gate 22 Part 1 on_done mismatch (done=%d ok=%d)\n",
              guest_import_a_done(), guest_import_a_ok());
      return 1;
    }
    int ir = -1, ig = -1, ib = -1;
    dl22 = GetTickCount() + 2000;
    while ((LONG)(dl22 - GetTickCount()) > 0 && !g_quit_seen) {
      present_now(wid22);
      if (read_child_pixel_rgb(child22, 48, 48, &ir, &ig, &ib) &&
          ir > 180 && ig < 80 && ib < 70) {
        break;
      }
      pump_ms(20);
    }
    guest_detach(wid22);
    pump_ms(160);
    if (ir <= 180 || ig >= 80 || ib >= 70) {
      fprintf(stderr, "FAIL: Gate 22 Part 1 pixel mismatch rgb=(%d,%d,%d) want (~220,~40,~30)\n", ir, ig, ib);
      return 1;
    }

    // Part 2: Message-loop regression: inside A's callback, accept B on a live global target,
    // detach the last surface, and pump messages inside WM_PARENTNOTIFY(WM_DESTROY) until the outside
    // wake is eaten. The 200 ms pump below gives its first frame's fence time to reap; whether a
    // closed window's kept resources also ask for a tick here is recorded (b_graves), not excluded:
    // this part shows that B comes on a later tick of the embed timer; Part 3a shows that an accepted
    // request arms that timer when no other deadline is pending. Verify:
    // - nested loop actually consumed an outside wake (WM_APP, wParam 1);
    // - immediately when the outer tick message returns (before pumping any next message), B == 0;
    // - B is delivered once on a subsequent WM_TIMER tick of that same embed message window with 0
    //   live guest surfaces, wid==0, 0 post-detach guest frames.
    int widM = guest_attach((void *)winA, "ImportLoop", 0);
    if (widM <= 0 || pump_until_frame(guest_frames, widM, 0, 2000) <= 0) {
      fprintf(stderr, "FAIL: Gate 22 ImportLoop attach/initial frame failed (wid=%d)\n", widM);
      return 1;
    }
    pump_ms(200);
    g_gate22_b_done_fn = guest_import_b_done;
    g_gate22_pump_fired = 0;
    g_gate22_b_before_pump = -1;
    g_gate22_b_after_pump = -1;
    g_gate22_nested_wakes = 0;
    g_gate22_nested_wake_hwnd = NULL;
    g_gate22_pump_on_destroy = 1;
    int accA = guest_import_loop_start(widM, 7001, 7002, 64, 64);
    if (accA != 1) {
      fprintf(stderr, "FAIL: Gate 22 Part 2 loop_start failed (acc=%d)\n", accA);
      return 1;
    }
    int b_after_outer_tick = -1;
    dl22 = GetTickCount() + 2000;
    while ((LONG)(dl22 - GetTickCount()) > 0 && !g_quit_seen && guest_import_a_done() == 0) {
      MSG m;
      if (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
        if (!pump_dispatch_one(&m)) break;
        if (guest_import_a_done() > 0) {
          b_after_outer_tick = guest_import_b_done();
          break;
        }
      } else {
        Sleep(2);
      }
    }
    UINT b_tick_msg = 0;
    HWND b_tick_hwnd = NULL;
    WPARAM b_tick_id = 0;
    dl22 = GetTickCount() + 2000;
    while ((LONG)(dl22 - GetTickCount()) > 0 && !g_quit_seen && guest_import_b_done() == 0) {
      MSG m;
      if (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
        UINT cur_msg = m.message;
        HWND cur_hwnd = m.hwnd;
        WPARAM cur_wp = m.wParam;
        if (!pump_dispatch_one(&m)) break;
        if (guest_import_b_done() > 0) {
          b_tick_msg = cur_msg;
          b_tick_hwnd = cur_hwnd;
          b_tick_id = cur_wp;
          break;
        }
      } else {
        Sleep(2);
      }
    }
    int b_graves = graves_in(16.0) >= 0.0 ? 1 : 0;
    pump_ms(40);
    int post_frames = guest_import_post_frames();
    int live_after = guest_import_live_surfaces();
    int b_wid = guest_import_b_wid();
    int a_done = guest_import_a_done(), a_ok = guest_import_a_ok();
    int b_acc = guest_import_b_accepted(), b_done = guest_import_b_done(), b_ok = guest_import_b_ok();
    if (!g_gate22_pump_fired || g_gate22_nested_wakes < 1 || !g_gate22_nested_wake_hwnd ||
        b_tick_hwnd != g_gate22_nested_wake_hwnd || g_gate22_b_before_pump != 0 ||
        g_gate22_b_after_pump != 0 || b_after_outer_tick != 0 || b_tick_msg != WM_TIMER ||
        a_done != 1 || a_ok != 1 || b_acc != 1 || b_done != 1 || b_ok != 1 ||
        b_wid != 0 || live_after != 0 || post_frames != 0) {
      fprintf(stderr,
              "FAIL: Gate 22 Part 2 message-loop regression failed (pump=%d wakes=%d wake_hwnd=%p tick_hwnd=%p "
              "tick_id=%llu b_graves=%d b_pre=%d b_post=%d b_outer=%d b_tick_msg=0x%x a=%d/%d b_acc=%d b=%d/%d "
              "b_wid=%d guest_live=%d guest_post_frames=%d)\n",
              g_gate22_pump_fired, g_gate22_nested_wakes, (void *)g_gate22_nested_wake_hwnd,
              (void *)b_tick_hwnd, (unsigned long long)b_tick_id, b_graves, g_gate22_b_before_pump,
              g_gate22_b_after_pump, b_after_outer_tick, b_tick_msg, a_done, a_ok, b_acc, b_done, b_ok,
              b_wid, live_after, post_frames);
      return 1;
    }

    // Part 3a: an accept outside any tick, with no live surface, whose wake the host takes away.
    // Control first, with nothing requested: the embed message window (the one the nested wake and B's
    // timer belong to) must get neither that timer nor a WM_APP for GATE22_QUIET_MS, and each time the
    // queue is empty mb_render_graves_ask_in_ms must report nothing kept for a closed window (what is
    // kept asks for a tick on its own); each one seen restarts the wait. Then the request: its wake is
    // removed undispatched, so with no other deadline pending the result can only come on a tick of
    // that same timer, armed by the accepted request. A deadline armed before the control and due after
    // it, or one arising after the request, would not be told apart.
    // Parts 3a and 3b leave the host in a state no later gate may rely on (one outside wake taken away
    // undispatched, a no-op listener installed): Gate 22 stays the last gate.
    HWND e_hwnd = b_tick_hwnd;
    DWORD quiet_t0 = GetTickCount();
    DWORD quiet_from = quiet_t0;
    int quiet_ok = 0, quiet_seen = 0;
    while ((LONG)(quiet_t0 + 3000 - GetTickCount()) > 0 && !g_quit_seen) {
      MSG m;
      if (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
        int counts = m.hwnd == e_hwnd && (m.message == WM_APP || (m.message == WM_TIMER && m.wParam == b_tick_id));
        if (!pump_dispatch_one(&m)) break;
        if (counts) {
          quiet_seen++;
          quiet_from = GetTickCount();
        }
      } else if (graves_in(16.0) >= 0.0) {
        quiet_from = GetTickCount();
        Sleep(2);
      } else if (GetTickCount() - quiet_from >= GATE22_QUIET_MS) {
        quiet_ok = 1;
        break;
      } else {
        Sleep(2);
      }
    }
    DWORD quiet_ms = GetTickCount() - quiet_t0;
    if (!quiet_ok) {
      fprintf(stderr,
              "FAIL: Gate 22 Part 3a control: the embed window did not go quiet (seen=%d graves_in=%.1f after %lums)\n",
              quiet_seen, graves_in(16.0), (unsigned long)quiet_ms);
      return 1;
    }
    int accC = guest_import_global_start(7002, 64, 64);
    DWORD c_t0 = GetTickCount();
    int eaten_wakes = 0, eaten_other = 0;
    {
      MSG m;
      while (PeekMessageW(&m, e_hwnd, WM_APP, WM_APP, PM_REMOVE)) {
        // a WM_QUIT returned by this filtered PeekMessageW goes to the shared exit handling, uncounted
        if (m.message == WM_QUIT) {
          pump_dispatch_one(&m);
          break;
        }
        if (m.wParam == 1) eaten_wakes++;
        else eaten_other++;
      }
    }
    if (g_quit_seen) {
      fprintf(stderr, "FAIL: Gate 22 Part 3a saw WM_QUIT while removing the request's wake\n");
      return 1;
    }
    UINT c_tick_msg = 0;
    HWND c_tick_hwnd = NULL;
    WPARAM c_tick_id = 0;
    dl22 = GetTickCount() + 2000;
    while ((LONG)(dl22 - GetTickCount()) > 0 && !g_quit_seen && guest_import_b_done() == 0) {
      MSG m;
      if (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
        UINT cur_msg = m.message;
        HWND cur_hwnd = m.hwnd;
        WPARAM cur_wp = m.wParam;
        if (!pump_dispatch_one(&m)) break;
        if (guest_import_b_done() > 0) {
          c_tick_msg = cur_msg;
          c_tick_hwnd = cur_hwnd;
          c_tick_id = cur_wp;
          break;
        }
      } else {
        Sleep(2);
      }
    }
    DWORD c_ms = GetTickCount() - c_t0;
    int c_done = guest_import_b_done(), c_ok = guest_import_b_ok();
    int same_timer = (c_tick_msg == WM_TIMER && c_tick_hwnd == e_hwnd && c_tick_id == b_tick_id) ? 1 : 0;
    if (accC != 1 || eaten_wakes != 1 || c_done != 1 || c_ok != 1 || !same_timer) {
      fprintf(stderr,
              "FAIL: Gate 22 Part 3a out-of-guard fallback failed (acc=%d eaten_wakes=%d eaten_other=%d done=%d/%d "
              "tick_msg=0x%x same_timer=%d quiet=%lums c=%lums)\n",
              accC, eaten_wakes, eaten_other, c_done, c_ok, c_tick_msg, same_timer, (unsigned long)quiet_ms,
              (unsigned long)c_ms);
      return 1;
    }

    // Part 3b: mb_embed_import_revoke bypasses the admission gate (works while outside listener is NULL).
    // Offering 7001 again right after revoking it is a white-box probe: it checks that frame 7001 is no
    // longer registered after the revoke. An embedder never reuses a frame id.
    host_set_outside(NULL);
    int sup_off = guest_import_supported();
    import_revoke(7001);
    host_set_outside(gate22_dummy_outside);
    int sup_on = guest_import_supported();
    int reoffer_ok = import_offer(7001, mb_win_import_tex_handle(tex22a));

    guest_import_cleanup();
    import_revoke(7001);
    import_revoke(7002);
    mb_win_import_tex_destroy(tex22b);
    mb_win_import_tex_destroy(tex22a);
    mb_win_import_producer_destroy(prod22);
    DWORD g22_ms = GetTickCount() - g22_t0;
    if (sup_off != 0 || sup_on != 1 || reoffer_ok != 1) {
      fprintf(stderr,
              "FAIL: Gate 22 Part 3b revoke bypass failed (sup_off=%d sup_on=%d reoffer_ok=%d elapsed=%lums)\n",
              sup_off, sup_on, reoffer_ok, (unsigned long)g22_ms);
      return 1;
    }
    printf("Gate 22 texture_import ok (px=(%d,%d,%d) nested_wakes=%d b_outer=%d b_tick=0x%x b=%d/%d b_wid=%d guest_live=%d "
           "guest_post_frames=%d b_graves=%d quiet=%lums quiet_seen=%d eaten_wakes=%d eaten_other=%d c_tick=0x%x "
           "same_timer=%d c=%lums revoke_bypass=%d elapsed=%lums)\n",
           ir, ig, ib, g_gate22_nested_wakes, b_after_outer_tick, b_tick_msg, b_done, b_ok, b_wid, live_after, post_frames,
           b_graves, (unsigned long)quiet_ms, quiet_seen, eaten_wakes, eaten_other, c_tick_msg, same_timer,
           (unsigned long)c_ms, reoffer_ok, (unsigned long)g22_ms);
  }
  log_gate_ms("22", &gate_t0);
  // Gate 23: a surface its host keeps out of sight from the start, a web page in it (host.m's Gate 4h): its tree made
  // and the page up, sized and heard with nothing asking, nothing presented and nothing built at rest; a page that does
  // not stop talking building no more often than away_frames.h has it, and no frame of the others; what it shows changed
  // there, its size too, then shown: its first frame presented whole, the page told its size. In a window not shown, in
  // one of no size, and a texture hidden as it is attached (its tree alone: a texture has no window to make a web view
  // in, in sight or out of it). Before them one by itself, hidden alone as it is attached in a window on the screen, or
  // in one shown right after, with no other's page to wake it. And in a window at 1.5 of its points, at 2 as it is shown,
  // no word of it to the surface (INVAR_SCALE stands in for the monitor's: no display of a runner's has another).
  {
    frames_fn guest_made = (frames_fn)GetProcAddress(lib, "guest_embed_made");
    frames_fn guest_page_width = (frames_fn)GetProcAddress(lib, "guest_embed_page_width");
    frames_fn guest_page_said = (frames_fn)GetProcAddress(lib, "guest_embed_page_said");
    focus_fn guest_page_chat = (focus_fn)GetProcAddress(lib, "guest_embed_page_chat");
    frames_fn guest_presents = (frames_fn)GetProcAddress(lib, "guest_embed_presents");
    frames_fn guest_first_whole = (frames_fn)GetProcAddress(lib, "guest_embed_first_whole");
    focus_fn tex_visible = (focus_fn)GetProcAddress(lib, "mb_embed_set_texture_visible");
    int (*guest_put_env)(const char *) = (int (*)(const char *))GetProcAddress(lib, "guest_embed_put_env");
    if (!guest_put_env || !guest_made || !guest_page_width || !guest_page_said || !guest_page_chat || !guest_presents ||
        !guest_first_whole || !tex_visible) {
      fprintf(stderr, "FAIL: Gate 23 missing guest_embed_page_* exports\n");
      return 1;
    }
    for (int order = 0; order < 2; order++) {
      HWND winV = CreateWindowExW(0, wc.lpszClassName, L"Host V", WS_POPUP, 800, 80, 300, 200, NULL, NULL, wc.hInstance, NULL);
      if (winV && order == 0) ShowWindow(winV, SW_SHOWNOACTIVATE);
      pump_ms(60);
      int widV = winV ? guest_attach((void *)winV, "HiddenPage", 0) : -1;
      if (widV <= 0) {
        fprintf(stderr, "FAIL: Gate 23 attach in a window on the screen failed\n");
        return 1;
      }
      ShowWindow((HWND)guest_view(widV), SW_HIDE);
      if (order == 1) ShowWindow(winV, SW_SHOWNOACTIVATE);
      DWORD dlV = GetTickCount() + 20000;
      while ((LONG)(dlV - GetTickCount()) > 0 && !g_quit_seen && guest_page_width(widV) <= 0) pump_ms(10);
      int outV = guest_page_width(widV), madeV = guest_made(widV), presentsV = guest_presents(widV);
      pump_ms(300);
      int restV = guest_frames(widV);
      pump_ms(300);
      int movedV = guest_frames(widV) - restV;
      ShowWindow((HWND)guest_view(widV), SW_SHOWNA);
      dlV = GetTickCount() + 8000;
      while ((LONG)(dlV - GetTickCount()) > 0 && !g_quit_seen && guest_presents(widV) <= 0) pump_ms(10);
      if (outV <= 0 || madeV != 1 || presentsV != 0 || movedV != 0 || guest_presents(widV) <= 0 || !guest_first_whole(widV) ||
          guest_made(widV) != 1) {
        fprintf(stderr,
                "FAIL: Gate 23 hidden alone as it is attached (%d: its window shown before, 1 after): tree made %d (want 1), the page %d wide (want 300 of its points), "
                "presented %d (want 0), %d frames built at rest (want 0); shown, %d presented (want 1 at least), the first whole "
                "%d (want 1), tree made %d (want 1)\n",
                order, madeV, outV, presentsV, movedV, guest_presents(widV), guest_first_whole(widV), guest_made(widV));
        return 1;
      }
      guest_detach(widV);
      DestroyWindow(winV);
    }
    HWND winH = CreateWindowExW(0, wc.lpszClassName, L"Host H", WS_POPUP, 800, 80, 320, 400, NULL, NULL, wc.hInstance, NULL);
    HWND winN = CreateWindowExW(0, wc.lpszClassName, L"Host N", WS_POPUP, 800, 80, 0, 0, NULL, NULL, wc.hInstance, NULL);
    int widH = winH ? guest_attach((void *)winH, "HiddenPage", 0) : -1;
    int widN = winN ? guest_attach((void *)winN, "HiddenPage", 0) : -1;
    int widT = guest_attach_tex_mode("HiddenPage");
    if (widH <= 0 || widN <= 0 || widT <= 0) {
      fprintf(stderr, "FAIL: Gate 23 attach out of sight failed (%d, %d, %d)\n", widH, widN, widT);
      return 1;
    }
    tex_visible(widT, 0);
    // (a page's pixels are the window's at its scale)
    HDC dc = GetDC(winH);
    int dpi = dc ? GetDeviceCaps(dc, LOGPIXELSX) : 96;
    if (dc) ReleaseDC(winH, dc);
    int wantH = MulDiv(320, 96, dpi), wantN = MulDiv(240, 96, dpi), wantShown = MulDiv(420, 96, dpi);
#define G23_NEAR(a, b) ((a) - (b) <= 1 && (b) - (a) <= 1)
    DWORD dl23 = GetTickCount() + 20000;
    while ((LONG)(dl23 - GetTickCount()) > 0 && !g_quit_seen &&
           !(G23_NEAR(guest_page_width(widH), wantH) && G23_NEAR(guest_page_width(widN), wantN) &&
             guest_made(widT) == 1))
      pump_ms(10);
    if (!G23_NEAR(guest_page_width(widH), wantH) || !G23_NEAR(guest_page_width(widN), wantN) ||
        guest_made(widH) != 1 || guest_made(widN) != 1 || guest_made(widT) != 1 ||
        guest_presents(widH) + guest_presents(widN) + guest_presents(widT) != 0) {
      fprintf(stderr,
              "FAIL: Gate 23 out of sight: trees made %d, %d, %d (want 1 each), pages %d and %d wide (want %d and %d), "
              "frames %d, %d, %d, presented %d, %d, %d (want 0)\n",
              guest_made(widH), guest_made(widN), guest_made(widT), guest_page_width(widH), guest_page_width(widN),
              wantH, wantN, guest_frames(widH), guest_frames(widN), guest_frames(widT),
              guest_presents(widH), guest_presents(widN), guest_presents(widT));
      return 1;
    }
    pump_ms(300);
    int restH = guest_frames(widH), restN = guest_frames(widN), restT = guest_frames(widT);
    pump_ms(300);
    if (guest_frames(widH) != restH || guest_frames(widN) != restN || guest_frames(widT) != restT ||
        guest_page_said(widT) != 0) {
      fprintf(stderr,
              "FAIL: Gate 23 at rest out of sight, built %d, %d, %d frames more (want 0), tex page said %d (want 0)\n",
              guest_frames(widH) - restH, guest_frames(widN) - restN, guest_frames(widT) - restT,
              guest_page_said(widT));
      return 1;
    }
    int saidH = guest_page_said(widH);
    DWORD talk0 = GetTickCount();
    guest_page_chat(widH, 2000);
    pump_ms(2300);
    double talked = (GetTickCount() - talk0) / 1000.0;
    int builtH = guest_frames(widH) - restH, wordsH = guest_page_said(widH) - saidH;
    int most23 = 62 + (int)(10.0 * talked);
    if (wordsH < 100 || builtH > most23 || guest_frames(widN) != restN || guest_frames(widT) != restT ||
        guest_presents(widH) != 0) {
      fprintf(stderr,
              "FAIL: Gate 23 a page talking for %.1f s: %d words heard (want 100 at least), %d frames built (at most %d), "
              "%d and %d of the others' (want 0), %d presented (want 0)\n",
              talked, wordsH, builtH, most23, guest_frames(widN) - restN, guest_frames(widT) - restT, guest_presents(widH));
      return 1;
    }
    guest_poke(widH);
    SetWindowPos(winH, NULL, 0, 0, 420, 460, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    SetWindowPos((HWND)guest_view(widH), NULL, 0, 0, 420, 460, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    pump_ms(60);
    ShowWindow(winH, SW_SHOWNOACTIVATE);
    guest_poke(widT);
    tex_visible(widT, 1);
    dl23 = GetTickCount() + 8000;
    while ((LONG)(dl23 - GetTickCount()) > 0 && !g_quit_seen &&
           !(guest_presents(widH) > 0 && guest_presents(widT) > 0 && G23_NEAR(guest_page_width(widH), wantShown)))
      pump_ms(10);
    if (guest_presents(widH) <= 0 || guest_presents(widT) <= 0 || !guest_first_whole(widH) || !guest_first_whole(widT) ||
        !G23_NEAR(guest_page_width(widH), wantShown) || guest_page_said(widT) != 0) {
      fprintf(stderr,
              "FAIL: Gate 23 shown: %d and %d presented (want 1 at least), the first whole %d and %d (want 1), the page %d "
              "wide (want %d), tex page said %d (want 0)\n",
              guest_presents(widH), guest_presents(widT), guest_first_whole(widH), guest_first_whole(widT),
              guest_page_width(widH), wantShown, guest_page_said(widT));
      return 1;
    }
    guest_detach(widT);
    guest_detach(widN);
    guest_detach(widH);
    DestroyWindow(winN);
    DestroyWindow(winH);
    guest_put_env("INVAR_SCALE=1.5");
    HWND winS = CreateWindowExW(0, wc.lpszClassName, L"Host S", WS_POPUP, 800, 80, 330, 450, NULL, NULL, wc.hInstance, NULL);
    int widS = winS ? guest_attach((void *)winS, "HiddenPage", 0) : -1;
    dl23 = GetTickCount() + 20000;
    while (widS > 0 && (LONG)(dl23 - GetTickCount()) > 0 && !g_quit_seen && !G23_NEAR(guest_page_width(widS), 220))
      pump_ms(10);
    int outS = guest_page_width(widS), presentsS = guest_presents(widS);
    guest_put_env("INVAR_SCALE=2");
    ShowWindow(winS, SW_SHOWNOACTIVATE);
    dl23 = GetTickCount() + 8000;
    while (widS > 0 && (LONG)(dl23 - GetTickCount()) > 0 && !g_quit_seen &&
           !(guest_presents(widS) > 0 && G23_NEAR(guest_page_width(widS), 165)))
      pump_ms(10);
    if (widS <= 0 || !G23_NEAR(outS, 220) || presentsS != 0 || guest_presents(widS) <= 0 || !guest_first_whole(widS) ||
        !G23_NEAR(guest_page_width(widS), 165)) {
      fprintf(stderr,
              "FAIL: Gate 23 at 1.5, shown at 2: surface %d, the page %d wide out of sight (want 220), presented %d (want 0); "
              "shown, %d presented (want 1 at least), the first whole %d (want 1), the page %d wide (want 165)\n",
              widS, outS, presentsS, guest_presents(widS), guest_first_whole(widS), guest_page_width(widS));
      return 1;
    }
    guest_put_env("INVAR_SCALE=");
#undef G23_NEAR
    guest_detach(widS);
    DestroyWindow(winS);
    pump_ms(60);
    printf("Gate 23 out of sight ok (pages %d and %d wide, %d words in %d frames, first presented whole at %d; 220 at 1.5, whole and 165 "
           "at 2)\n",
           wantH, wantN, wordsH, builtH, wantShown);
  }
  log_gate_ms("23", &gate_t0);
  // Gate 24: a surface made ready before it is shown (win.h mb_embed_prepare_show). A window of the host's in red, on
  // the screen, a surface with a page in it hidden there: made ready, its frame presented and its page told it shows
  // while it is still hidden, READY told once however often it is asked; shown, the first thing seen of it is its page
  // (never white, nor a page of another size or as it was before), the first time and every time it is hidden and shown
  // again, after a change of page or size since READY too; the show takes no longer than it may. The same with the whole
  // host window hidden and shown. Then each other end: shown without waiting, withdrawn, timed out, detached, forgotten.
  // Its host telling nothing (the surface merely shown) is held to nothing here but the time it takes.
  {
    frames_fn guest_page_width = (frames_fn)GetProcAddress(lib, "guest_embed_page_width");
    frames_fn guest_page_said = (frames_fn)GetProcAddress(lib, "guest_embed_page_said");
    focus_fn guest_page_chat = (focus_fn)GetProcAddress(lib, "guest_embed_page_chat");
    focus_fn guest_page_busy = (focus_fn)GetProcAddress(lib, "guest_embed_page_busy");
    frames_fn guest_presents = (frames_fn)GetProcAddress(lib, "guest_embed_presents");
    set_prepared_fn set_prepared = (set_prepared_fn)GetProcAddress(lib, "mb_embed_set_prepared_callback");
    prepare_show_fn prepare_show = (prepare_show_fn)GetProcAddress(lib, "mb_embed_prepare_show");
    cancel_prepare_fn cancel_prepare = (cancel_prepare_fn)GetProcAddress(lib, "mb_embed_cancel_prepare");
    if (!guest_page_width || !guest_page_said || !guest_page_chat || !guest_page_busy || !guest_presents ||
        !set_prepared || !prepare_show || !cancel_prepare) {
      fprintf(stderr, "FAIL: Gate 24 missing exports\n");
      return 1;
    }
#define G24_CHECK(cond)                                                                                              \
  do {                                                                                                               \
    if (!(cond)) {                                                                                                   \
      fprintf(stderr, "FAIL: Gate 24 line %d: %s (told %d, last %d)\n", __LINE__, #cond, pr_n,                       \
              pr_n ? (int)pr_told[pr_n - 1].how : 0);                                                                \
      return 1;                                                                                                      \
    }                                                                                                                \
  } while (0)
    WNDCLASSEXW rc24 = {sizeof rc24};
    rc24.lpfnWndProc = red_host_wndproc;
    rc24.hInstance = GetModuleHandleW(NULL);
    rc24.lpszClassName = L"InvarPreparedHost";
    RegisterClassExW(&rc24);
    set_prepared(pr_on);
    G24_CHECK(prepare_show(0) == 0 && prepare_show(9999) == 0);
    HWND behind = CreateWindowExW(WS_EX_TOPMOST, rc24.lpszClassName, L"", WS_POPUP | WS_VISIBLE, G24_X, G24_Y, G24_W, G24_H,
                                  NULL, NULL, rc24.hInstance, NULL);
    UpdateWindow(behind);
    const COLORREF green = RGB(0, 160, 0), blue = RGB(0, 0, 160), purple = RGB(160, 0, 160);
    double most = 0;
    // (shows of the surface by itself with its window's ground seen first: the compositor may take the window's showing and
    // what it draws in two compositions all the same, 2 in 3730 shows measured; one is let pass, no other colour ever.
    // Not held to a point of itself (win_app.c embed_hold_shown) it is one in ten and more)
    int grounds = 0, shows = 0;
#define G24_GROUND(top) ((top) == own && seen_page > 0 && seen_other == seen_ground && ++grounds <= 1)
    // Two more, in a window never shown, left to themselves while the rest is tried: one ready and forgotten, one of no
    // size, which has no frame to be ready with.
    HWND winF = CreateWindowExW(0, rc24.lpszClassName, L"", WS_POPUP, 0, 0, G24_W, G24_H, NULL, NULL, rc24.hInstance, NULL);
    int widF = guest_attach((void *)winF, "HiddenPage", 0), widZ = guest_attach((void *)winF, "HiddenPage", 0);
    G24_CHECK(widF > 0 && widZ > 0);
    SetWindowPos((HWND)guest_view(widZ), NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    DWORD dl24 = GetTickCount() + 20000;
    while ((LONG)(dl24 - GetTickCount()) > 0 && !g_quit_seen && guest_page_width(widF) <= 0) pump_ms(5);
    pump_ms(100);
    uint64_t tZ = prepare_show(widZ), tF = prepare_show(widF);
    G24_CHECK(pr_wait(tF, PR_READY, 3000));
    double forgot_at = now_ms();
    pump_ms(200);
    int saidF = guest_page_said(widF);
    // whole: the host's window itself hidden, then shown with the surface in it
    for (int whole = 0; whole < 2; whole++) {
      HWND win = CreateWindowExW(WS_EX_TOPMOST, rc24.lpszClassName, L"", WS_POPUP, G24_X, G24_Y, G24_W, G24_H, NULL, NULL,
                                 rc24.hInstance, NULL);
      int wid = guest_attach((void *)win, "HiddenPage", 0);
      G24_CHECK(wid > 0);
      HWND own = (HWND)guest_view(wid), top = whole ? win : own;
      if (!whole) {
        ShowWindow(own, SW_HIDE);
        ShowWindow(win, SW_SHOWNOACTIVATE);
        UpdateWindow(win);
      }
      dl24 = GetTickCount() + 20000;
      while ((LONG)(dl24 - GetTickCount()) > 0 && !g_quit_seen && guest_page_width(wid) <= 0) pump_ms(5);
      G24_CHECK(guest_page_width(wid) > 0);
      pump_ms(100);
      for (int round = 0; round < 5; round++) {
        if (whole && (round == 2 || round == 3)) continue;
        // (0 first shown, 1 again, 2 its page changed before it is asked, 3 changed once ready, 4 sized once ready)
        if (round) {
          ShowWindow(top, SW_HIDE);
          pump_ms(60);
        }
        if (round == 2) guest_page_chat(wid, -1), pump_ms(100);
        if (round == 4) SetWindowPos(own, NULL, 0, 0, 260, 340, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE), pump_ms(100);
        COLORREF want = whole || round < 2 ? green : round == 2 ? blue : purple;
        int presents = guest_presents(wid), said = guest_page_said(wid);
        double from = now_ms();
        uint64_t t = prepare_show(wid);
        G24_CHECK(t != 0 && prepare_show(wid) == t && pr_count(t, 0) == 0);
        G24_CHECK(pr_wait(t, PR_READY, 3000));
        double ready = now_ms() - from;
        G24_CHECK(guest_presents(wid) > presents && !IsWindowVisible(own));
        // (the page's word that it is seen)
        dl24 = GetTickCount() + 1000;
        while ((LONG)(dl24 - GetTickCount()) > 0 && guest_page_said(wid) == said) pump_ms(1);
        G24_CHECK(guest_page_said(wid) > said);
        if (round == 3) guest_page_chat(wid, -2), pump_ms(150);
        if (round == 4) {
          SetWindowPos(own, NULL, 0, 0, G24_W, G24_H, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
          dl24 = GetTickCount() + 2000;
          while ((LONG)(dl24 - GetTickCount()) > 0 && guest_page_width(wid) < 300) pump_ms(1);
          pump_ms(150);
        }
        double took = 0;
        int right = seen_shown(top, want, 150, &took);
        if (took > most) most = took;
        printf("Gate 24 %s round %d: ready in %.0f ms, shown in %.1f ms, the page in %d pictures of %ld\n",
               whole ? "window" : "surface", round, ready, took, seen_page, (long)seen_n);
        shows += !whole;
        if (!right && !G24_GROUND(top)) {
          fprintf(stderr, "FAIL: Gate 24 %s round %d: %d points of %ld pictures neither red nor the page's (the first %06lx), %d with the page\n",
                  whole ? "window" : "surface", round, seen_other, (long)seen_n, (unsigned long)seen_first_other, seen_page);
          return 1;
        }
        // (100 ms is the wait's bound, the frame's own drawing beside it: a software rasterizer's here)
        G24_CHECK(took < 300);
        G24_CHECK(pr_count(t, 0) == 1);
      }
      if (whole) {
        guest_detach(wid);
        DestroyWindow(win);
        continue;
      }
      // Shown again and again: a few times where the ground was never first, and where it was once, enough of them to
      // tell the two apart (above), a second time failing.
      for (int k = 0; k < (grounds ? 40 : 10); k++) {
        ShowWindow(own, SW_HIDE);
        pump_ms(50 + k * 7 % 17);
        uint64_t again = prepare_show(wid);
        G24_CHECK(again != 0 && pr_wait(again, PR_READY, 3000));
        double took = 0;
        int right = seen_shown(own, purple, 80, &took);
        if (took > most) most = took;
        shows++;
        if (!right && !G24_GROUND(own)) {
          fprintf(stderr, "FAIL: Gate 24 surface shown again %d: %d points of %ld pictures neither red nor the page's (the first %06lx), %d with the page\n",
                  k, seen_other, (long)seen_n, (unsigned long)seen_first_other, seen_page);
          return 1;
        }
      }
      // Shown without waiting: told all the same, once; and asked while seen: ready, at no cost to what is seen.
      ShowWindow(own, SW_HIDE);
      pump_ms(60);
      uint64_t t = prepare_show(wid);
      int drew = guest_presents(wid);
      ShowWindow(own, SW_SHOWNA);
      // (drawn once for its showing, not again as the position change of the same showing comes)
      G24_CHECK(guest_presents(wid) == drew + 1);
      G24_CHECK(pr_wait(t, PR_READY, 3000));
      uint64_t t2 = prepare_show(wid);
      G24_CHECK(t2 != 0 && t2 != t && pr_wait(t2, PR_READY, 3000));
      ShowWindow(own, SW_HIDE);
      pump_ms(60);
      // A surface never at rest, its own bar moving without end: ready like any, in no more than a few of its frames;
      // then shown, drawn once for it.
      guest_page_busy(wid, 1);
      for (int k = 0; k < 4; k++) {
        double from = now_ms();
        drew = guest_presents(wid);
        t = prepare_show(wid);
        G24_CHECK(pr_wait(t, PR_READY, 3000));
        printf("Gate 24 surface in motion %d: ready in %.0f ms, drawn %d times\n", k, now_ms() - from,
               guest_presents(wid) - drew);
        G24_CHECK(pr_count(t, 0) == 1);
        drew = guest_presents(wid);
        if (k % 2) SetWindowPos(own, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        else ShowWindow(own, SW_SHOWNA);
        G24_CHECK(IsWindowVisible(own) && guest_presents(wid) == drew + 1);
        pump_ms(100);
        G24_CHECK(guest_presents(wid) > drew + 2);
        ShowWindow(own, SW_HIDE);
        pump_ms(60);
      }
      guest_page_busy(wid, 0);
      pump_ms(100);
      // Withdrawn: told once, the page out of sight again; the ticket asked next is another, a late cancel of the first
      // nothing to it. Withdrawn once ready: nothing more said.
      t = prepare_show(wid);
      cancel_prepare(wid, t);
      G24_CHECK(pr_wait(t, PR_CANCELLED, 1000));
      t2 = prepare_show(wid);
      G24_CHECK(t2 != t);
      cancel_prepare(wid, t);
      G24_CHECK(pr_wait(t2, PR_READY, 3000));
      pump_ms(100);
      int said = guest_page_said(wid);
      cancel_prepare(wid, t2);
      pump_ms(250);
      G24_CHECK(guest_page_said(wid) == said + 1);
      G24_CHECK(pr_count(t, 0) == 1 && pr_count(t2, 0) == 1);
      // Detached while it is asked: told once.
      t = prepare_show(wid);
      guest_detach(wid);
      G24_CHECK(pr_wait(t, PR_DETACHED, 1000));
      pump_ms(100);
      G24_CHECK(pr_count(t, 0) == 1);
      // Merely shown, nothing asked: right all the same, and as bounded.
      int plain = guest_attach((void *)win, "HiddenPage", 0);
      G24_CHECK(plain > 0);
      ShowWindow((HWND)guest_view(plain), SW_HIDE);
      dl24 = GetTickCount() + 5000;
      while ((LONG)(dl24 - GetTickCount()) > 0 && !g_quit_seen && guest_page_width(plain) <= 0) pump_ms(5);
      G24_CHECK(guest_page_width(plain) > 0);
      pump_ms(100);
      double from = now_ms();
      ShowWindow((HWND)guest_view(plain), SW_SHOWNA);
      double took = now_ms() - from;
      printf("Gate 24 surface shown, nothing asked: %.1f ms\n", took);
      G24_CHECK(took < 300);
      guest_detach(plain);
      DestroyWindow(win);
    }
    // The one of no size given up on, told once; the forgotten one put back, its page told it is out of sight.
    G24_CHECK(pr_wait(tZ, PR_TIMED_OUT, 5000) && pr_count(tZ, 0) == 1);
    G24_CHECK(pr_wait(tF, PR_LAPSED, 8000));
    double lapsed = now_ms() - forgot_at;
    dl24 = GetTickCount() + 1000;
    while ((LONG)(dl24 - GetTickCount()) > 0 && guest_page_said(widF) == saidF) pump_ms(1);
    G24_CHECK(guest_page_said(widF) == saidF + 1 && pr_count(tF, 0) == 2 && lapsed > 4000);
    guest_detach(widZ);
    guest_detach(widF);
    DestroyWindow(winF);
    DestroyWindow(behind);
    set_prepared(NULL);
#undef G24_CHECK
#undef G24_GROUND
    printf("Gate 24 made ready ok (%d words, a show of %.1f ms at most, the ground first in %d of %d)\n", pr_n, most, grounds, shows);
  }
  log_gate_ms("24", &gate_t0);
  DestroyWindow(winA);
  DestroyWindow(winB);
  pump_ms(60);
  if (g_quit_seen) {
    fprintf(stderr, "FAIL: Gate 5 — embedded host saw unexpected WM_QUIT!\n");
    return 1;
  }

  printf("{\"ok\":true,\"platform\":\"windows\",\"widA\":%d,\"widB\":%d,\"framesA\":%d,\"framesBInitial\":%d,\"framesBAfterDetachA\":%d,\"framesReusedAfterHostDestroy\":%d,\"imeChineseOk\":%s,\"submitOnReturnOk\":%s,\"cycles50\":true,\"noWmQuit\":true}\n",
         widA, widB, fA, fB_before, fB_after, fReused, imeOk ? "true" : "false", submitOk ? "true" : "false");
  fflush(stdout);
  return (imeOk && submitOk) ? 0 : 1;
}
