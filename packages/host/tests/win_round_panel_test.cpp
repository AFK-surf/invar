// Rounded borderless floating panel on a real Windows desktop (packages/host/native/win_backdrop.h, hit_rects.h).
//
// The same clips as the host uses for a 12 point panel: the actual lower HostBackdropBrush target
// and the renderer's rectangle clip on the upper DirectComposition target. The popup passes clicks
// through its corners using the host's raw mouse and extended style helpers.
//
// The production entry is checked first. Where it declines the material (a software adapter such as
// the basic display driver, which samples opaque black), the panel must still show what is under it.
// The test-only entry then attaches the real lower tree anyway, to check both clips, their soft
// edges and click routing; it says nothing about what a hardware GPU samples.
//
// Another process (this program run with `--under`) holds a window under it whose colour is switched between black and
// white. What the screen shows is read back (the composed desktop, BitBlt with CAPTUREBLT) and checked:
//   1. the outside of a corner follows the window under it as a point off the panel does (no square of backdrop or
//      ground left at the corner);
//   2. the corner's arc has pixels between the panel and what is under it (antialiased, not a hard cut);
//   3. a click at the outside of a corner reaches the other process's window, a click inside the panel does not;
// and, the panel made click-through for a while (as it is while the pointer is at a corner), the same pixels again.
//
// Skipped (exit 0) before Windows 11 22H2 (build 22621, the system backdrop) or with no interactive desktop to read;
// INVAR_REQUIRE_ROUND_PANEL=1 makes a skip on 22621 or later a failure.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dcomp.h>
#include <dwmapi.h>
#include <dxgi1_2.h>
#include <roapi.h>
#include <windows.ui.h>
#include <windows.ui.viewmanagement.h>
#include <windows.ui.composition.h>
#include <windows.ui.composition.desktop.h>
#include <windows.ui.composition.interop.h>
#include <windows.graphics.effects.interop.h>
#include <DispatcherQueue.h>
#include <d2d1effects.h>
#include <asyncinfo.h>
#include <wrl.h>
#include <wrl/wrappers/corewrappers.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define MB_NO_MOONBIT_H
#include "win.h"
#include "win_panel_backdrop.h"
#include "win_panel_clip.h"
#include "hit_rects.h"
#include "win_backdrop.h"

// This executable owns the D3D device. Keep the emergency fallback off so the production
// adapter check still runs on a basic display driver.
static int emergency_fallback;
extern "C" int mb_render_is_software_fallback(void) { return emergency_fallback; }
static uint64_t panel_dev_gen = 1;
extern "C" uint64_t mb_render_device_gen(void) { return panel_dev_gen; }
static int software_adapter;
static int supported;

static int failed;

#define CHECK(cond, msg)                                                  \
  do {                                                                    \
    if (!(cond)) {                                                        \
      fprintf(stderr, "FAIL %s:%d: %s (%s)\n", __FILE__, __LINE__, (msg), #cond); \
      failed = 1;                                                         \
    }                                                                     \
  } while (0)

static double now_ms(void) {
  LARGE_INTEGER f, c;
  QueryPerformanceFrequency(&f);
  QueryPerformanceCounter(&c);
  return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

static void pump(void) {
  MSG msg;
  while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
}

static void pump_for(DWORD ms) {
  double until = now_ms() + (double)ms;
  while (now_ms() < until) {
    pump();
    Sleep(5);
  }
}

// Observe the runner's settings without changing them. The host still has to attach the effect.
static void log_transparency_policy(void) {
  DWORD value = 0, bytes = sizeof value;
  LSTATUS rc = RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                            L"EnableTransparency", RRF_RT_REG_DWORD, NULL, &value, &bytes);
  if (rc == ERROR_SUCCESS) printf("win_round_panel: EnableTransparency=%lu\n", value);
  else printf("win_round_panel: EnableTransparency unavailable (%ld)\n", rc);

  HRESULT init = RoInitialize(RO_INIT_SINGLETHREADED);
  HRESULT hr = init;
  boolean enabled = false;
  if (SUCCEEDED(init)) {
    {
      using namespace Microsoft::WRL;
      ComPtr<IInspectable> settings;
      ComPtr<ABI::Windows::UI::ViewManagement::IUISettings4> effects;
      hr = RoActivateInstance(Wrappers::HStringReference(RuntimeClass_Windows_UI_ViewManagement_UISettings).Get(), &settings);
      if (SUCCEEDED(hr)) hr = settings.As(&effects);
      if (SUCCEEDED(hr)) hr = effects->get_AdvancedEffectsEnabled(&enabled);
    }
    RoUninitialize();
  }
  if (SUCCEEDED(hr)) printf("win_round_panel: AdvancedEffectsEnabled=%d\n", (int)enabled);
  else printf("win_round_panel: AdvancedEffectsEnabled unavailable (0x%08lx)\n", (unsigned long)hr);
}

static int attach_backdrop(HWND h, int w, int height, float radius) {
  double start = now_ms();
  int attached = supported ? mb_win_panel_backdrop_set(h, w, height, radius, 1)
                           : mb_win_panel_backdrop_set_unchecked(h, w, height, radius);
  if (!attached) return 0;
  while (mb_win_panel_backdrop_status(h) == 0 && now_ms() - start < 3000.0) pump_for(10);
  int status = mb_win_panel_backdrop_status(h);
  printf("win_round_panel: host backdrop status %d after %.0f ms\n", status, now_ms() - start);
  return status == 1;
}

static uint32_t os_build(void) {
  typedef LONG(WINAPI * rtl_get_version)(OSVERSIONINFOW *);
  HMODULE nt = GetModuleHandleW(L"ntdll.dll");
  rtl_get_version get = nt ? (rtl_get_version)(void *)GetProcAddress(nt, "RtlGetVersion") : NULL;
  OSVERSIONINFOW v;
  memset(&v, 0, sizeof v);
  v.dwOSVersionInfoSize = sizeof v;
  if (!get || get(&v) != 0) return 0;
  return (uint32_t)v.dwBuildNumber;
}

// ---- the other process: a plain window under the panel, black or white, telling of the clicks it takes ----

#define UNDER_SET_COLOUR (WM_APP + 1)
static COLORREF under_colour = RGB(0, 0, 0);
static HANDLE under_click_evt;

static LRESULT CALLBACK under_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case UNDER_SET_COLOUR:
      under_colour = wp ? RGB(255, 255, 255) : RGB(0, 0, 0);
      InvalidateRect(h, NULL, TRUE);
      UpdateWindow(h);
      return 1;
    case WM_ERASEBKGND: {
      RECT r;
      GetClientRect(h, &r);
      HBRUSH b = CreateSolidBrush(under_colour);
      FillRect((HDC)wp, &r, b);
      DeleteObject(b);
      return 1;
    }
    case WM_LBUTTONDOWN:
      if (under_click_evt) SetEvent(under_click_evt);
      return 0;
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_CLOSE: DestroyWindow(h); return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
  }
  return DefWindowProcW(h, msg, wp, lp);
}

static int run_under(int x, int y, int w, int h, const wchar_t *ready_name, const wchar_t *click_name) {
  HANDLE ready = OpenEventW(EVENT_MODIFY_STATE, FALSE, ready_name);
  under_click_evt = OpenEventW(EVENT_MODIFY_STATE, FALSE, click_name);
  if (!ready || !under_click_evt) return 3;
  WNDCLASSW wc;
  memset(&wc, 0, sizeof wc);
  wc.lpfnWndProc = under_proc;
  wc.hInstance = GetModuleHandleW(NULL);
  wc.lpszClassName = L"InvarRoundPanelUnder";
  if (!RegisterClassW(&wc)) return 4;
  HWND u = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, wc.lpszClassName, L"under", WS_POPUP, x, y, w, h, NULL,
                           NULL, wc.hInstance, NULL);
  if (!u) return 5;
  ShowWindow(u, SW_SHOWNOACTIVATE);
  SetWindowPos(u, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  UpdateWindow(u);
  SetEvent(ready);
  MSG msg;
  while (GetMessageW(&msg, NULL, 0, 0) > 0) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  return 0;
}

// ---- this process: the panel ----

struct Panel {
  HWND h;
  double corner_hit_r;
  int no_redir;
  int layered_by_ignores;
  int clicks;
  int style_flips;
  MbHitRects hr;
};
static Panel panel;

// As win_app.c's win_hit_rects_refresh_slot and win_apply_ignores_mouse: the pointer where it is now, judged against
// the rounded corners, the window made click-through (WS_EX_LAYERED | WS_EX_TRANSPARENT) where it is outside them.
static void panel_refresh_hit(void) {
  if (!panel.h) return;
  POINT p;
  RECT c;
  int takes = 1;
  if (GetCursorPos(&p) && ScreenToClient(panel.h, &p) && GetClientRect(panel.h, &c)) {
    double k = GetDpiForWindow(panel.h) / 96.0;
    if (k <= 0.0) k = 1.0;
    takes = mb_hit_region_takes(&panel.hr, panel.corner_hit_r, (double)p.x / k, (double)p.y / k, 0.5 / k,
                                (double)(c.right - c.left) / k, (double)(c.bottom - c.top) / k);
  }
  int region = panel.hr.active || panel.corner_hit_r > 0.0;
  int eff = mb_hit_rects_effective_ignores(0, region, takes, GetCapture() == panel.h);
  LONG_PTR cur = GetWindowLongPtrW(panel.h, GWL_EXSTYLE);
  int need_lwa = 0;
  uint32_t next_u = mb_win_ignores_mouse_ex_style((uint32_t)cur, eff, &panel.layered_by_ignores, panel.no_redir,
                                                  &need_lwa);
  LONG_PTR next = (cur & ~(LONG_PTR)(WS_EX_LAYERED | WS_EX_TRANSPARENT)) |
                  ((LONG_PTR)next_u & (LONG_PTR)(WS_EX_LAYERED | WS_EX_TRANSPARENT));
  if (next != cur) {
    SetWindowLongPtrW(panel.h, GWL_EXSTYLE, next);
    if (need_lwa) SetLayeredWindowAttributes(panel.h, 0, 255, LWA_ALPHA);
    SetWindowPos(panel.h, NULL, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    panel.style_flips++;
  }
}

static LRESULT CALLBACK panel_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_INPUT: panel_refresh_hit(); break;
    case WM_MOUSEMOVE: panel_refresh_hit(); return 0;
    case WM_LBUTTONDOWN: panel.clicks++; return 0;
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_ERASEBKGND: return 1;
  }
  return DefWindowProcW(h, msg, wp, lp);
}

struct Gpu {
  ID3D11Device *dev;
  ID3D11DeviceContext *ctx;
  IDXGISwapChain1 *chain;
  IDCompositionDevice *dcomp;
  IDCompositionTarget *target;
  IDCompositionVisual *visual;
  IDCompositionRectangleClip *clip;
};

template <class T> static void rel(T *&p) {
  if (p) p->Release();
  p = NULL;
}

static void gpu_free(Gpu *g) {
  rel(g->clip);
  rel(g->visual);
  rel(g->target);
  rel(g->dcomp);
  rel(g->chain);
  rel(g->ctx);
  rel(g->dev);
}

// A premultiplied composition swap chain on the panel (as win_render.cpp's composed chain), its ground cleared to a
// translucent blue (premultiplied 0.2, 0.3, 0.45 at alpha 0.5) and presented.
static int gpu_make(Gpu *g, HWND h, int pw, int ph, float radius, const float *color = NULL) {
  memset(g, 0, sizeof *g);
  D3D_DRIVER_TYPE kinds[2] = {D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP};
  HRESULT hr = E_FAIL;
  for (int i = 0; i < 2 && FAILED(hr); i++) {
    hr = D3D11CreateDevice(NULL, kinds[i], NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, NULL, 0, D3D11_SDK_VERSION, &g->dev,
                           NULL, &g->ctx);
    if (SUCCEEDED(hr)) printf("win_round_panel: D3D11 driver %s\n", kinds[i] == D3D_DRIVER_TYPE_WARP ? "WARP" : "hardware");
  }
  if (FAILED(hr)) return 0;
  IDXGIDevice *dxgi_dev = NULL;
  IDXGIAdapter *adapter = NULL;
  IDXGIFactory2 *factory = NULL;
  if (FAILED(g->dev->QueryInterface(__uuidof(IDXGIDevice), (void **)&dxgi_dev)) ||
      FAILED(dxgi_dev->GetAdapter(&adapter)) ||
      FAILED(adapter->GetParent(__uuidof(IDXGIFactory2), (void **)&factory))) {
    rel(factory);
    rel(adapter);
    rel(dxgi_dev);
    return 0;
  }
  DXGI_ADAPTER_DESC desc = {};
  if (SUCCEEDED(adapter->GetDesc(&desc))) {
    software_adapter = desc.VendorId == 0x1414 && desc.DeviceId == 0x008c;
    IDXGIAdapter1 *a1 = NULL;
    if (SUCCEEDED(adapter->QueryInterface(IID_PPV_ARGS(&a1)))) {
      DXGI_ADAPTER_DESC1 d1 = {};
      if (SUCCEEDED(a1->GetDesc1(&d1)) && (d1.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) software_adapter = 1;
      rel(a1);
    }
    char name[512] = {};
    WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof name, NULL, NULL);
    printf("win_round_panel: DXGI adapter %s (vendor %04x device %04x)\n", name, desc.VendorId, desc.DeviceId);
  }
  DXGI_SWAP_CHAIN_DESC1 d;
  memset(&d, 0, sizeof d);
  d.Width = (UINT)pw;
  d.Height = (UINT)ph;
  d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  d.SampleDesc.Count = 1;
  d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  d.BufferCount = 2;
  d.Scaling = DXGI_SCALING_STRETCH;
  d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
  d.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
  hr = factory->CreateSwapChainForComposition(g->dev, &d, NULL, &g->chain);
  int ok = SUCCEEDED(hr) && SUCCEEDED(DCompositionCreateDevice(dxgi_dev, __uuidof(IDCompositionDevice),
                                                                (void **)&g->dcomp)) &&
           SUCCEEDED(g->dcomp->CreateTargetForHwnd(h, TRUE, &g->target)) &&
           SUCCEEDED(g->dcomp->CreateVisual(&g->visual)) && SUCCEEDED(g->visual->SetContent(g->chain)) &&
           SUCCEEDED(mb_win_panel_clip(g->dcomp, g->visual, &g->clip, pw, ph, radius)) &&
           SUCCEEDED(g->target->SetRoot(g->visual));
  rel(factory);
  rel(adapter);
  rel(dxgi_dev);
  if (!ok) return 0;
  ID3D11Texture2D *back = NULL;
  ID3D11RenderTargetView *rtv = NULL;
  if (FAILED(g->chain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&back)) ||
      FAILED(g->dev->CreateRenderTargetView(back, NULL, &rtv))) {
    rel(back);
    return 0;
  }
  float ground[4] = {0.2f, 0.3f, 0.45f, 0.5f};
  g->ctx->ClearRenderTargetView(rtv, color ? color : ground);
  rel(rtv);
  rel(back);
  if (FAILED(g->chain->Present(1, 0))) return 0;
  return SUCCEEDED(g->dcomp->Commit());
}

// ---- reading the screen ----

struct Shot {
  int x, y, w, h;
  uint8_t *px;  // BGRA, rows from the top
};

static int shot_take(Shot *s, int x, int y, int w, int h) {
  s->x = x, s->y = y, s->w = w, s->h = h;
  s->px = (uint8_t *)calloc((size_t)w * (size_t)h, 4);
  if (!s->px) return 0;
  HDC screen = GetDC(NULL);
  HDC mem = CreateCompatibleDC(screen);
  BITMAPINFO bi;
  memset(&bi, 0, sizeof bi);
  bi.bmiHeader.biSize = sizeof bi.bmiHeader;
  bi.bmiHeader.biWidth = w;
  bi.bmiHeader.biHeight = -h;
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  void *bits = NULL;
  HBITMAP bm = CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
  int ok = 0;
  if (bm) {
    HGDIOBJ was = SelectObject(mem, bm);
    if (BitBlt(mem, 0, 0, w, h, screen, x, y, SRCCOPY | CAPTUREBLT)) {
      GdiFlush();
      memcpy(s->px, bits, (size_t)w * (size_t)h * 4);
      ok = 1;
    }
    SelectObject(mem, was);
    DeleteObject(bm);
  }
  DeleteDC(mem);
  ReleaseDC(NULL, screen);
  return ok;
}

// The luma (0..255) at screen point (sx, sy) of the shot.
static double shot_luma(const Shot *s, int sx, int sy) {
  int x = sx - s->x, y = sy - s->y;
  if (x < 0 || y < 0 || x >= s->w || y >= s->h) return -1.0;
  const uint8_t *p = s->px + ((size_t)y * (size_t)s->w + (size_t)x) * 4;
  return 0.0722 * p[0] + 0.7152 * p[1] + 0.2126 * p[2];
}

static void shot_say(const Shot *s, int sx, int sy, const char *what) {
  int x = sx - s->x, y = sy - s->y;
  if (x < 0 || y < 0 || x >= s->w || y >= s->h) return;
  const uint8_t *p = s->px + ((size_t)y * (size_t)s->w + (size_t)x) * 4;
  printf("  %-26s (%4d,%4d) rgb %3u %3u %3u\n", what, sx, sy, p[2], p[1], p[0]);
}

static double absd(double v) { return v < 0.0 ? -v : v; }

struct Reading {
  double corner[4], outside, inside, edge_mid;
  double diag[24];
  double patch[14][14];
  int diag_n;
};

// The panel's client area at (px, py) on the screen, pw x ph pixels; `rpx` the clip radius in pixels.
static int read_panel(Reading *r, int px, int py, int pw, int ph, int rpx, const char *label) {
  const int m = 24;
  Shot s;
  if (!shot_take(&s, px - m, py - m, pw + 2 * m, ph + 2 * m)) return 0;
  // (the outside of each corner: its very corner pixel, past the arc of the rounded clip)
  r->corner[0] = shot_luma(&s, px, py);
  r->corner[1] = shot_luma(&s, px + pw - 1, py);
  r->corner[2] = shot_luma(&s, px, py + ph - 1);
  r->corner[3] = shot_luma(&s, px + pw - 1, py + ph - 1);
  r->outside = shot_luma(&s, px - m / 2, py - m / 2);
  r->inside = shot_luma(&s, px + pw / 2, py + ph / 2);
  r->edge_mid = shot_luma(&s, px + pw / 2, py + 2);
  r->diag_n = 0;
  for (int i = 0; i < 2 * rpx + 2 && r->diag_n < 24; i++) r->diag[r->diag_n++] = shot_luma(&s, px + i, py + i);
  printf("%s:\n", label);
  shot_say(&s, px, py, "corner top left");
  shot_say(&s, px + pw - 1, py, "corner top right");
  shot_say(&s, px, py + ph - 1, "corner bottom left");
  shot_say(&s, px + pw - 1, py + ph - 1, "corner bottom right");
  shot_say(&s, px - m / 2, py - m / 2, "outside");
  shot_say(&s, px + pw / 2, py + ph / 2, "inside");
  shot_say(&s, px + pw / 2, py + 2, "top edge middle");
  shot_say(&s, px + pw / 2, py, "top edge outermost");
  const int edge_x[] = {px + pw / 2, px + pw / 2, px, px + pw - 1};
  const int edge_y[] = {py, py + ph - 1, py + ph / 2, py + ph / 2};
  const int dx[] = {0, 0, 2, -2}, dy[] = {2, -2, 0, 0};
  printf("  edge luma outer/inner (top bottom left right):");
  for (int side = 0; side < 4; ++side) {
    double outer = shot_luma(&s, edge_x[side], edge_y[side]);
    double inner = shot_luma(&s, edge_x[side] + dx[side], edge_y[side] + dy[side]);
    printf(" %.1f/%.1f", outer, inner);
    CHECK(absd(outer - inner) <= 3.0, "each straight edge has full coverage at its outermost pixel");
  }
  printf("\n");
  printf("  top left 14x14 luma:\n");
  for (int y = 0; y < 14; ++y) {
    for (int x = 0; x < 14; ++x) {
      r->patch[y][x] = shot_luma(&s, px + x, py + y);
      printf(" %3.0f", r->patch[y][x]);
    }
    printf("\n");
  }
  printf("  diagonal luma from the top left corner:");
  for (int i = 0; i < r->diag_n; i++) printf(" %.0f", r->diag[i]);
  printf("\n");
  free(s.px);
  return 1;
}

static HWND under_h;

static void under_colour_set(int white) {
  SendMessageTimeoutW(under_h, UNDER_SET_COLOUR, (WPARAM)white, 0, SMTO_ABORTIFHUNG, 2000, NULL);
  for (int i = 0; i < 4; i++) {
    DwmFlush();
    pump_for(40);
  }
}

static void mouse_move_to(int x, int y) {
  INPUT in;
  memset(&in, 0, sizeof in);
  in.type = INPUT_MOUSE;
  int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
  int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
  in.mi.dx = (LONG)(((double)(x - vx) + 0.5) * 65536.0 / (double)vw);
  in.mi.dy = (LONG)(((double)(y - vy) + 0.5) * 65536.0 / (double)vh);
  in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
  SendInput(1, &in, sizeof in);
}

static void mouse_click(void) {
  INPUT in[2];
  memset(in, 0, sizeof in);
  in[0].type = in[1].type = INPUT_MOUSE;
  in[0].mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
  in[1].mi.dwFlags = MOUSEEVENTF_LEFTUP;
  SendInput(2, in, sizeof in[0]);
}

static int panel_transparent(void) {
  return (GetWindowLongPtrW(panel.h, GWL_EXSTYLE) & WS_EX_TRANSPARENT) != 0;
}

// Moves the pointer to (x, y) and waits (at most 1.5 s) till the panel's click-through is `want`.
static int pointer_to(int x, int y, int want) {
  mouse_move_to(x, y);
  double until = now_ms() + 1500.0;
  while (now_ms() < until) {
    pump();
    if (panel_transparent() == want) return 1;
    Sleep(5);
  }
  return panel_transparent() == want;
}

// Clicks where the pointer is: whether the other process's window took it, and whether the panel did.
static void click_here(HANDLE click_evt, int *under_took, int *panel_took) {
  ResetEvent(click_evt);
  int before = panel.clicks;
  mouse_click();
  double until = now_ms() + 1000.0;
  *under_took = 0;
  while (now_ms() < until) {
    pump();
    if (WaitForSingleObject(click_evt, 0) == WAIT_OBJECT_0) *under_took = 1;
    if (*under_took || panel.clicks != before) break;
    Sleep(5);
  }
  pump_for(60);
  if (WaitForSingleObject(click_evt, 0) == WAIT_OBJECT_0) *under_took = 1;
  *panel_took = panel.clicks != before;
}

static HRESULT enable_host_brush(HWND h) {
  BOOL enable = TRUE;
  return DwmSetWindowAttribute(h, MB_DWMWA_USE_HOSTBACKDROPBRUSH, &enable, sizeof enable);
}

#if defined(NTDDI_WIN10_CO) && NTDDI_VERSION >= NTDDI_WIN10_CO
static_assert(MB_DWMWA_VISIBLE_FRAME_BORDER_THICKNESS == DWMWA_VISIBLE_FRAME_BORDER_THICKNESS,
              "visible frame border attribute");
#endif

static LRESULT CALLBACK inset_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == WM_NCCALCSIZE && wp && !IsZoomed(h)) {
    NCCALCSIZE_PARAMS *nc = (NCCALCSIZE_PARAMS *)lp;
    LONG top = nc->rgrc[0].top;
    DefWindowProcW(h, msg, wp, lp);
    nc->rgrc[0].top = top;
    return 0;
  }
  return DefWindowProcW(h, msg, wp, lp);
}

static void test_inset_border(uint32_t build) {
  WNDCLASSW wc = {};
  wc.hInstance = GetModuleHandleW(NULL);
  wc.lpszClassName = L"InsetBorderTest";
  wc.lpfnWndProc = inset_proc;
  if (!RegisterClassW(&wc)) { CHECK(0, "register inset window"); return; }
  HWND h = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW,
                           40, 40, 320, 240, NULL, NULL, wc.hInstance, NULL);
  CHECK(h != NULL, "create inset window");
  if (h) {
    ShowWindow(h, SW_SHOWNOACTIVATE);
    Gpu g = {};
    const int want_w = 240, want_h = 120;
    const float green[4] = {0.0f, 1.0f, 0.0f, 1.0f};
    int ready = gpu_make(&g, h, want_w, want_h, 0, green);
    CHECK(ready, "create inset composition visual");
    for (int state = 0; state < 2; ++state) {
      if (state) ShowWindow(h, SW_MAXIMIZE);
      UINT border = 0;
      HRESULT hr = DwmGetWindowAttribute(h, MB_DWMWA_VISIBLE_FRAME_BORDER_THICKNESS, &border, sizeof border);
      CHECK((IsZoomed(h) != 0) == (state != 0), "expected window state");
      int px = mb_win_inset_top_border_px(1, 0, IsZoomed(h), 0, 0, ready, border, SUCCEEDED(hr));
      if (build >= MB_WIN11_FIRST_BUILD) {
        CHECK(SUCCEEDED(hr), "query visible border");
        CHECK(state ? px == 0 : (border > 0 && border <= 16 && px == (int)border), "inset in physical pixels");
      } else {
        CHECK(px == 0, "no inset on older Windows builds");
      }
      if (!state && ready && build >= MB_WIN11_FIRST_BUILD) {
        RECT frame = {0, 0, want_w, want_h}, rc = {};
        CHECK(AdjustWindowRectExForDpi(&frame, WS_OVERLAPPEDWINDOW, FALSE, 0, GetDpiForWindow(h)), "size inset frame");
        frame.top = -px;
        CHECK(SetWindowPos(h, HWND_TOPMOST, 0, 0, frame.right - frame.left, frame.bottom - frame.top,
                           SWP_NOMOVE | SWP_NOACTIVATE), "place inset frame");
        CHECK(GetClientRect(h, &rc) && rc.right == want_w && rc.bottom - px == want_h, "exact inset canvas size");
      }
      if (ready) CHECK(SUCCEEDED(g.visual->SetOffsetY((float)px)) && SUCCEEDED(g.dcomp->Commit()), "commit root offset");
      if (!state && ready && build >= MB_WIN11_FIRST_BUILD) {
        CHECK(SUCCEEDED(DwmFlush()), "flush inset frame");
        pump_for(60);
        POINT pt = {want_w / 2, px};
        CHECK(ClientToScreen(h, &pt), "locate inset canvas");
        Shot shot = {};
        int captured = shot_take(&shot, pt.x, pt.y, 1, want_h);
        CHECK(captured, "capture inset canvas");
        if (captured) {
          const int rows[] = {1, want_h - 2};
          for (int y : rows) {
            const uint8_t *rgb = shot.px + 4 * y;
            CHECK(rgb[1] > 180 && rgb[1] > rgb[0] + 80 && rgb[1] > rgb[2] + 80, "green at inset canvas edge");
          }
        }
        free(shot.px);
      }
    }
    gpu_free(&g);
    DestroyWindow(h);
  }
  UnregisterClassW(wc.lpszClassName, wc.hInstance);
}

// ---- the lower target's per-thread state at thread and process exit ----
//
// ExitProcess runs a thread_local destructor from a TLS callback under the loader lock, while WinRT and
// CoreMessaging may be unloading: releasing the compositor or shutting its dispatcher queue down there faults
// and leaves the process to the error reporter for seconds. At process exit the state is dropped, not
// released; a thread ending while the process lives still releases it.

static volatile LONG dtor_calls, dtor_shutdown, dtor_live;

// (may run under the loader lock: raw Win32 only)
static void on_panel_dtor(int shutting_down, int had_live) {
  InterlockedExchange(&dtor_shutdown, shutting_down);
  InterlockedExchange(&dtor_live, had_live);
  InterlockedIncrement(&dtor_calls);
  char line[48] = "panel_dtor: shutdown=0 had_live=0\n";
  line[21] = (char)('0' + (shutting_down ? 1 : 0));
  line[32] = (char)('0' + (had_live ? 1 : 0));
  DWORD wrote = 0;
  WriteFile(GetStdHandle(STD_ERROR_HANDLE), line, (DWORD)strlen(line), &wrote, NULL);
}

// A popup holding a live lower target on this thread (the panel, its compositor, the thread's dispatcher
// queue and its WinRT apartment).
static HWND hold_lower_target(const wchar_t *cls, int *attached) {
  WNDCLASSW wc;
  memset(&wc, 0, sizeof wc);
  wc.lpfnWndProc = DefWindowProcW;
  wc.hInstance = GetModuleHandleW(NULL);
  wc.lpszClassName = cls;
  RegisterClassW(&wc);
  HWND h = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, cls, L"", WS_POPUP,
                           -400, -400, 64, 64, NULL, NULL, wc.hInstance, NULL);
  *attached = h ? mb_win_panel_backdrop_set_unchecked(h, 64, 64, 8.0f) : 0;
  return h;
}

// (this program run with `--exit-shutdown`)
static int run_exit_shutdown(void) {
  mb_win_panel_backdrop_test_set_dtor_cb(on_panel_dtor);
  int attached = 0;
  HWND h = hold_lower_target(L"InvarRoundPanelExit", &attached);
  fprintf(stderr, "exit_shutdown: window %d, attached %d, status %d\n", h != NULL, attached,
          h ? mb_win_panel_backdrop_status(h) : -1);
  fflush(stderr);
  ExitProcess(h && attached ? 0 : 2);
}

static void test_exit_shutdown(void) {
  SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
  HANDLE rd = NULL, wr = NULL;
  CHECK(CreatePipe(&rd, &wr, &sa, 0), "stderr pipe made");
  if (!rd) return;
  SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
  char exe[MAX_PATH];
  GetModuleFileNameA(NULL, exe, MAX_PATH);
  char cmd[MAX_PATH + 32];
  snprintf(cmd, sizeof cmd, "\"%s\" --exit-shutdown", exe);
  STARTUPINFOA si;
  PROCESS_INFORMATION pi;
  memset(&si, 0, sizeof si);
  memset(&pi, 0, sizeof pi);
  si.cb = sizeof si;
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
  si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
  si.hStdError = wr;
  double start = now_ms();
  BOOL spawned = CreateProcessA(NULL, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi);
  CloseHandle(wr);
  CHECK(spawned, "the exit-shutdown process started");
  if (!spawned) {
    CloseHandle(rd);
    return;
  }
  // (drain whatever is there without waiting on it, so neither a full pipe nor a child stuck holding its end of
  // the pipe can stop the clock)
  char out[4096];
  DWORD len = 0;
  auto drain = [&]() {
    DWORD avail = 0, got = 0;
    while (len < sizeof out - 1 && PeekNamedPipe(rd, NULL, 0, NULL, &avail, NULL) && avail) {
      DWORD want = avail < (DWORD)(sizeof out - 1 - len) ? avail : (DWORD)(sizeof out - 1 - len);
      if (!ReadFile(rd, out + len, want, &got, NULL) || !got) break;
      len += got;
    }
  };
  double deadline = start + 10000.0;
  DWORD waited = WAIT_TIMEOUT;
  while (waited != WAIT_OBJECT_0 && now_ms() < deadline) {
    drain();
    waited = WaitForSingleObject(pi.hProcess, 10);
  }
  double took = now_ms() - start;
  if (waited != WAIT_OBJECT_0) {
    TerminateProcess(pi.hProcess, 1);
    WaitForSingleObject(pi.hProcess, 2000);
  }
  drain();
  out[len] = 0;
  DWORD code = 1;
  GetExitCodeProcess(pi.hProcess, &code);
  printf("win_round_panel: exit-shutdown process exit %lu in %.0f ms, stderr:\n%s", (unsigned long)code, took, out);
  CHECK(waited == WAIT_OBJECT_0, "the exit-shutdown process ended");
  CHECK(code == 0, "the exit-shutdown process exits 0");
  CHECK(took < 3000.0, "the exit-shutdown process exits within 3 s");
  CHECK(strstr(out, "exit_shutdown: window 1, attached 1,") != NULL, "the exit-shutdown process attached a lower target");
  CHECK(strstr(out, "panel_dtor: shutdown=1 had_live=1\n") != NULL,
        "live lower target dropped without teardown at process exit");
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  CloseHandle(rd);
}

static DWORD WINAPI worker_holding_target(void *) {
  int attached = 0;
  HWND h = hold_lower_target(L"InvarRoundPanelWorker", &attached);
  pump_for(50);
  // (the window outlives the thread's teardown: a thread that ends with its panel still up)
  return h && attached ? 1 : 0;
}

static void test_thread_exit(void) {
  mb_win_panel_backdrop_test_set_dtor_cb(on_panel_dtor);
  InterlockedExchange(&dtor_calls, 0);
  double start = now_ms();
  HANDLE t = CreateThread(NULL, 0, worker_holding_target, NULL, 0, NULL);
  CHECK(t != NULL, "worker thread started");
  if (!t) return;
  DWORD waited = WaitForSingleObject(t, 10000);
  double took = now_ms() - start;
  if (waited != WAIT_OBJECT_0) {
    // (a thread stuck in its teardown: nothing it shares can be read, and the process cannot wait for it)
    printf("win_round_panel: worker still running after %.0f ms\n", took);
    CHECK(0, "worker thread ended");
    fflush(stdout);
    fflush(stderr);
    ExitProcess(1);
  }
  DWORD worker_code = 0;
  GetExitCodeThread(t, &worker_code);
  CloseHandle(t);
  printf("win_round_panel: worker attached %lu, ended in %.0f ms, teardowns %ld, shutdown=%ld had_live=%ld\n",
         (unsigned long)worker_code, took, dtor_calls, dtor_shutdown, dtor_live);
  CHECK(worker_code == 1, "worker thread attached a lower target");
  CHECK(dtor_calls == 1, "worker thread's lower target torn down once");
  CHECK(dtor_shutdown == 0 && dtor_live == 1, "a thread ending while the process lives releases its lower target");
  mb_win_panel_backdrop_test_set_dtor_cb(NULL);
}

static COLORREF probe_bg_color = RGB(255, 255, 255);

static LRESULT CALLBACK probe_bg_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_ERASEBKGND: {
      RECT r;
      GetClientRect(h, &r);
      HBRUSH b = CreateSolidBrush(probe_bg_color);
      FillRect((HDC)wp, &r, b);
      DeleteObject(b);
      return 1;
    }
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
  }
  return DefWindowProcW(h, msg, wp, lp);
}

static void test_backdrop_effect(int bx, int by) {
  using namespace Microsoft::WRL;
  using Microsoft::WRL::Wrappers::HStringReference;
  namespace comp = ABI::Windows::UI::Composition;
  namespace fx = ABI::Windows::Graphics::Effects;
  namespace foundation = ABI::Windows::Foundation;
  namespace system_api = ABI::Windows::System;

  HRESULT ro_hr = RoInitialize(RO_INIT_SINGLETHREADED);
  CHECK(SUCCEEDED(ro_hr), "RoInitialize for backdrop effect test");
  if (FAILED(ro_hr)) return;

  {
    ComPtr<system_api::IDispatcherQueueStatics> queues;
    ComPtr<system_api::IDispatcherQueue> queue;
    CHECK(SUCCEEDED(RoGetActivationFactory(HStringReference(RuntimeClass_Windows_System_DispatcherQueue).Get(),
                                           IID_PPV_ARGS(&queues))) &&
              SUCCEEDED(queues->GetForCurrentThread(&queue)) && queue,
          "dispatcher queue present for backdrop effect test");

    ComPtr<IInspectable> comp_inst;
    ComPtr<comp::ICompositor> compositor;
    HRESULT hr = RoActivateInstance(HStringReference(RuntimeClass_Windows_UI_Composition_Compositor).Get(), &comp_inst);
    CHECK(SUCCEEDED(hr) && SUCCEEDED(comp_inst.As(&compositor)), "compositor created for backdrop effect test");

    ComPtr<comp::ICompositionEffectSourceParameterFactory> parameters;
    ComPtr<comp::ICompositionEffectSourceParameter> parameter;
    HStringReference key(L"Backdrop");
    hr = RoGetActivationFactory(
        HStringReference(RuntimeClass_Windows_UI_Composition_CompositionEffectSourceParameter).Get(),
        IID_PPV_ARGS(&parameters));
    CHECK(SUCCEEDED(hr) && SUCCEEDED(parameters->Create(key.Get(), &parameter)), "backdrop source parameter created");

    ComPtr<IUnknown> raw_effect;
    ComPtr<fx::IGraphicsEffect> root_effect;
    ComPtr<fx::IGraphicsEffectD2D1Interop> sat_fx;
    if (parameter) {
      hr = mb_win_panel_backdrop_test_create_effect(parameter.Get(), &raw_effect);
      CHECK(SUCCEEDED(hr) && raw_effect && SUCCEEDED(raw_effect.As(&root_effect)) &&
                SUCCEEDED(raw_effect.As(&sat_fx)),
            "backdrop effect graph created");
    }

    if (sat_fx) {
      GUID id = {};
      UINT count = 0;
      fx::GRAPHICS_EFFECT_PROPERTY_MAPPING map = fx::GRAPHICS_EFFECT_PROPERTY_MAPPING_UNKNOWN;
      CHECK(SUCCEEDED(sat_fx->GetEffectId(&id)) && IsEqualGUID(id, CLSID_D2D1Saturation),
            "root effect is CLSID_D2D1Saturation");
      CHECK(SUCCEEDED(sat_fx->GetPropertyCount(&count)) && count == 1, "saturation has 1 property");
      CHECK(SUCCEEDED(sat_fx->GetNamedPropertyMapping(L"Saturation", &count, &map)) && count == 0 &&
                map == fx::GRAPHICS_EFFECT_PROPERTY_MAPPING_DIRECT,
            "Saturation property maps directly to index 0");
      ComPtr<foundation::IPropertyValue> prop;
      foundation::PropertyType ptype = foundation::PropertyType_Empty;
      FLOAT sat_val = -1.0f;
      CHECK(SUCCEEDED(sat_fx->GetProperty(0, &prop)) && prop && SUCCEEDED(prop->get_Type(&ptype)) &&
                ptype == foundation::PropertyType_Single && SUCCEEDED(prop->GetSingle(&sat_val)) && sat_val == 1.0f,
            "saturation amount is Single 1.0f");
      prop.Reset();
      CHECK(sat_fx->GetProperty(1, &prop) == E_BOUNDS, "saturation property index 1 is E_BOUNDS");

      CHECK(SUCCEEDED(sat_fx->GetSourceCount(&count)) && count == 1, "saturation has 1 source");
      ComPtr<fx::IGraphicsEffectSource> blur_src;
      ComPtr<fx::IGraphicsEffectD2D1Interop> blur_fx;
      CHECK(SUCCEEDED(sat_fx->GetSource(0, &blur_src)) && blur_src && SUCCEEDED(blur_src.As(&blur_fx)),
            "saturation source is GaussianBlur interop effect");
      blur_src.Reset();
      CHECK(sat_fx->GetSource(1, &blur_src) == E_BOUNDS, "saturation source index 1 is E_BOUNDS");

      if (blur_fx) {
        CHECK(SUCCEEDED(blur_fx->GetEffectId(&id)) && IsEqualGUID(id, CLSID_D2D1GaussianBlur),
              "blur effect is CLSID_D2D1GaussianBlur");
        CHECK(SUCCEEDED(blur_fx->GetPropertyCount(&count)) && count == 3, "blur has 3 properties");

        CHECK(SUCCEEDED(blur_fx->GetNamedPropertyMapping(L"BlurAmount", &count, &map)) &&
                  count == D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION &&
                  map == fx::GRAPHICS_EFFECT_PROPERTY_MAPPING_DIRECT,
              "BlurAmount maps directly to STANDARD_DEVIATION");
        CHECK(SUCCEEDED(blur_fx->GetNamedPropertyMapping(L"Optimization", &count, &map)) &&
                  count == D2D1_GAUSSIANBLUR_PROP_OPTIMIZATION &&
                  map == fx::GRAPHICS_EFFECT_PROPERTY_MAPPING_DIRECT,
              "Optimization maps directly to OPTIMIZATION");
        CHECK(SUCCEEDED(blur_fx->GetNamedPropertyMapping(L"BorderMode", &count, &map)) &&
                  count == D2D1_GAUSSIANBLUR_PROP_BORDER_MODE &&
                  map == fx::GRAPHICS_EFFECT_PROPERTY_MAPPING_DIRECT,
              "BorderMode maps directly to BORDER_MODE");
        CHECK(blur_fx->GetNamedPropertyMapping(L"UnknownProp", &count, &map) == E_INVALIDARG,
              "unknown blur property returns E_INVALIDARG");

        FLOAT std_dev = -1.0f;
        UINT32 opt_val = 999, border_val = 999;
        CHECK(SUCCEEDED(blur_fx->GetProperty(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, &prop)) && prop &&
                  SUCCEEDED(prop->get_Type(&ptype)) && ptype == foundation::PropertyType_Single &&
                  SUCCEEDED(prop->GetSingle(&std_dev)) && std_dev == 30.0f,
              "blur standard deviation is Single 30.0f");
        prop.Reset();
        CHECK(SUCCEEDED(blur_fx->GetProperty(D2D1_GAUSSIANBLUR_PROP_OPTIMIZATION, &prop)) && prop &&
                  SUCCEEDED(prop->get_Type(&ptype)) && ptype == foundation::PropertyType_UInt32 &&
                  SUCCEEDED(prop->GetUInt32(&opt_val)) && opt_val == (UINT32)D2D1_GAUSSIANBLUR_OPTIMIZATION_BALANCED,
              "blur optimization is UInt32 BALANCED");
        prop.Reset();
        CHECK(SUCCEEDED(blur_fx->GetProperty(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, &prop)) && prop &&
                  SUCCEEDED(prop->get_Type(&ptype)) && ptype == foundation::PropertyType_UInt32 &&
                  SUCCEEDED(prop->GetUInt32(&border_val)) && border_val == (UINT32)D2D1_BORDER_MODE_HARD,
              "blur border mode is UInt32 HARD");
        prop.Reset();
        CHECK(blur_fx->GetProperty(3, &prop) == E_BOUNDS, "blur property index 3 is E_BOUNDS");

        CHECK(SUCCEEDED(blur_fx->GetSourceCount(&count)) && count == 1, "blur has 1 source");
        ComPtr<fx::IGraphicsEffectSource> leaf_src;
        ComPtr<IUnknown> leaf_id, param_id;
        CHECK(SUCCEEDED(blur_fx->GetSource(0, &leaf_src)) && leaf_src && SUCCEEDED(leaf_src.As(&leaf_id)) &&
                  SUCCEEDED(parameter.As(&param_id)) && leaf_id.Get() == param_id.Get(),
              "blur source is the Backdrop parameter");
        leaf_src.Reset();
        CHECK(blur_fx->GetSource(1, &leaf_src) == E_BOUNDS, "blur source index 1 is E_BOUNDS");
      }
    }

    ComPtr<comp::ICompositionEffectFactory> factory;
    if (compositor && root_effect) {
      hr = compositor->CreateEffectFactory(root_effect.Get(), &factory);
      CHECK(SUCCEEDED(hr) && factory, "CreateEffectFactory compiles GaussianBlur -> Saturation");
      if (factory) {
        comp::CompositionEffectFactoryLoadStatus state = comp::CompositionEffectFactoryLoadStatus_Pending;
        double start = now_ms();
        while (SUCCEEDED(factory->get_LoadStatus(&state)) &&
               state == comp::CompositionEffectFactoryLoadStatus_Pending && now_ms() - start < 3000.0) {
          pump_for(10);
        }
        HRESULT ext_err = S_OK;
        if (state != comp::CompositionEffectFactoryLoadStatus_Success) factory->get_ExtendedError(&ext_err);
        printf("win_round_panel: effect factory load status %d (ext 0x%08lx) after %.0f ms\n", (int)state,
               (unsigned long)ext_err, now_ms() - start);
        CHECK(state == comp::CompositionEffectFactoryLoadStatus_Success,
              "effect factory load status is Success");
      }
    }

    // Pixel check: render a crisp 160x120 black|white vertical step inside a ContainerVisual and
    // place a SpriteVisual using the exact effect graph (GaussianBlur -> Saturation) with a
    // CreateBackdropBrush() source on top. Using in-tree ColorBrush visuals + BackdropBrush works
    // on both hardware and software CI adapters (unlike HostBackdropBrush on the basic driver).
    const int bw = 160, bh = 120;
    WNDCLASSW bg_wc = {};
    bg_wc.lpfnWndProc = probe_bg_proc;
    bg_wc.hInstance = GetModuleHandleW(NULL);
    bg_wc.lpszClassName = L"InvarBlurProbeBg";
    RegisterClassW(&bg_wc);

    WNDCLASSW wc = {};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"InvarBlurProbe";
    RegisterClassW(&wc);

    // Own probe by bg (both WS_EX_TOPMOST) so Win32 keeps probe strictly above bg in Z-order.
    // Start bg white so an uncommitted probe reads 255 instead of passing off as black.
    probe_bg_color = RGB(255, 255, 255);
    HWND bg = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE, bg_wc.lpszClassName, L"", WS_POPUP,
                              bx - 16, by - 16, bw + 32, bh + 32, NULL, NULL, bg_wc.hInstance, NULL);
    CHECK(bg != NULL, "blur probe background window created");
    if (bg) {
      ShowWindow(bg, SW_SHOWNOACTIVATE);
      SetWindowPos(bg, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
      UpdateWindow(bg);
    }

    HWND probe = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE,
                                 wc.lpszClassName, L"", WS_POPUP, bx, by, bw, bh, bg, NULL, wc.hInstance, NULL);
    CHECK(probe != NULL, "blur probe window created");

    auto wait_commit = [&](const char *tag) {
      ComPtr<comp::ICompositor5> comp5;
      if (compositor && SUCCEEDED(compositor.As(&comp5))) {
        ComPtr<foundation::IAsyncAction> action;
        HRESULT chr = comp5->RequestCommitAsync(&action);
        if (SUCCEEDED(chr) && action) {
          ComPtr<foundation::IAsyncInfo> info;
          if (SUCCEEDED(action.As(&info))) {
            foundation::AsyncStatus st = foundation::AsyncStatus::Started;
            double start = now_ms();
            while (SUCCEEDED(info->get_Status(&st)) && st == foundation::AsyncStatus::Started &&
                   now_ms() - start < 1500.0) {
              pump_for(10);
            }
            printf("win_round_panel: blur probe commit (%s) hr=0x%08lx status=%d after %.0f ms\n", tag,
                   (unsigned long)chr, (int)st, now_ms() - start);
          }
        } else {
          printf("win_round_panel: blur probe RequestCommitAsync (%s) hr=0x%08lx\n", tag, (unsigned long)chr);
        }
      }
      for (int i = 0; i < 6; ++i) {
        DwmFlush();
        pump_for(40);
      }
    };

    ComPtr<comp::Desktop::ICompositorDesktopInterop> desktop_interop;
    ComPtr<comp::Desktop::IDesktopWindowTarget> desktop_target;
    ComPtr<comp::ICompositionTarget> comp_target;
    ComPtr<comp::IContainerVisual> root_container;
    ComPtr<comp::IVisual> root_visual;
    ComPtr<comp::IVisualCollection> children;
    ComPtr<comp::ICompositionColorBrush> black_brush, white_brush;
    ComPtr<comp::ICompositionBrush> black_in, white_in;
    ComPtr<comp::ISpriteVisual> left_sprite, right_sprite, blur_sprite;
    ComPtr<comp::IVisual> left_visual, right_visual, blur_visual;
    ComPtr<comp::ICompositor2> comp2;
    ComPtr<comp::ICompositionBackdropBrush> backdrop_brush;
    ComPtr<comp::ICompositionBrush> input_brush, output_brush;
    ComPtr<comp::ICompositionEffectBrush> effect_brush;

    if (probe && compositor && factory) {
      hr = compositor.As(&desktop_interop);
      if (SUCCEEDED(hr)) hr = desktop_interop->CreateDesktopWindowTarget(probe, FALSE, &desktop_target);
      if (SUCCEEDED(hr)) hr = desktop_target.As(&comp_target);
      if (SUCCEEDED(hr)) hr = compositor->CreateContainerVisual(&root_container);
      if (SUCCEEDED(hr)) hr = root_container.As(&root_visual);
      if (SUCCEEDED(hr)) hr = root_visual->put_Size(foundation::Numerics::Vector2{(float)bw, (float)bh});
      if (SUCCEEDED(hr)) hr = root_container->get_Children(&children);

      const ABI::Windows::UI::Color black = {255, 0, 0, 0};
      const ABI::Windows::UI::Color white = {255, 255, 255, 255};
      if (SUCCEEDED(hr)) hr = compositor->CreateColorBrushWithColor(black, &black_brush);
      if (SUCCEEDED(hr)) hr = compositor->CreateColorBrushWithColor(white, &white_brush);
      if (SUCCEEDED(hr)) hr = black_brush.As(&black_in);
      if (SUCCEEDED(hr)) hr = white_brush.As(&white_in);

      if (SUCCEEDED(hr)) hr = compositor->CreateSpriteVisual(&left_sprite);
      if (SUCCEEDED(hr)) hr = left_sprite.As(&left_visual);
      if (SUCCEEDED(hr)) hr = left_visual->put_Size(foundation::Numerics::Vector2{(float)(bw / 2), (float)bh});
      if (SUCCEEDED(hr)) hr = left_sprite->put_Brush(black_in.Get());

      if (SUCCEEDED(hr)) hr = compositor->CreateSpriteVisual(&right_sprite);
      if (SUCCEEDED(hr)) hr = right_sprite.As(&right_visual);
      if (SUCCEEDED(hr)) hr = right_visual->put_Offset(foundation::Numerics::Vector3{(float)(bw / 2), 0.0f, 0.0f});
      if (SUCCEEDED(hr)) hr = right_visual->put_Size(foundation::Numerics::Vector2{(float)(bw / 2), (float)bh});
      if (SUCCEEDED(hr)) hr = right_sprite->put_Brush(white_in.Get());

      if (SUCCEEDED(hr)) hr = children->InsertAtTop(left_visual.Get());
      if (SUCCEEDED(hr)) hr = children->InsertAtTop(right_visual.Get());
      if (SUCCEEDED(hr)) hr = comp_target->put_Root(root_visual.Get());
      printf("win_round_panel: blur probe base attach hr 0x%08lx\n", (unsigned long)hr);
      CHECK(SUCCEEDED(hr), "blur probe base step visual tree attached");

      if (SUCCEEDED(hr)) {
        ShowWindow(probe, SW_SHOWNOACTIVATE);
        SetWindowPos(probe, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        wait_commit("base");

        HWND prev = GetWindow(probe, GW_HWNDPREV);
        wchar_t prev_cls[64] = {};
        if (prev) GetClassNameW(prev, prev_cls, 63);
        RECT wr = {};
        GetWindowRect(probe, &wr);
        printf("win_round_panel: blur probe rect=(%ld,%ld,%ld,%ld) vis=%d prev=%p(%ls)\n", wr.left, wr.top, wr.right,
               wr.bottom, IsWindowVisible(probe), (void *)prev, prev_cls);

        const int ry = by + bh / 2;
        Shot base_shot = {};
        if (shot_take(&base_shot, bx - 16, by, bw + 32, bh)) {
          double u_out = shot_luma(&base_shot, bx - 8, ry);
          double u_left = shot_luma(&base_shot, bx + bw / 2 - 4, ry);
          double u_right = shot_luma(&base_shot, bx + bw / 2 + 4, ry);
          printf("win_round_panel: blur probe unblurred step: outside=%.1f left=%.1f right=%.1f\n", u_out, u_left,
                 u_right);
          CHECK(u_out > 235.0, "blur probe background starts white");
          CHECK(u_left < 20.0 && u_right > 235.0, "blur probe base step renders sharp black|white");
          free(base_shot.px);
        } else {
          CHECK(0, "blur probe base screen captured");
        }

        // Now turn bg black so SOFT border bleed would visibly darken the white right edge.
        probe_bg_color = RGB(0, 0, 0);
        if (bg) {
          InvalidateRect(bg, NULL, TRUE);
          UpdateWindow(bg);
        }
        hr = compositor.As(&comp2);
        if (SUCCEEDED(hr)) hr = comp2->CreateBackdropBrush(&backdrop_brush);
        if (SUCCEEDED(hr)) hr = backdrop_brush.As(&input_brush);
        if (SUCCEEDED(hr)) hr = factory->CreateBrush(&effect_brush);
        if (SUCCEEDED(hr)) hr = effect_brush->SetSourceParameter(key.Get(), input_brush.Get());
        if (SUCCEEDED(hr)) hr = effect_brush.As(&output_brush);
        if (SUCCEEDED(hr)) hr = compositor->CreateSpriteVisual(&blur_sprite);
        if (SUCCEEDED(hr)) hr = blur_sprite.As(&blur_visual);
        if (SUCCEEDED(hr)) hr = blur_visual->put_Size(foundation::Numerics::Vector2{(float)bw, (float)bh});
        if (SUCCEEDED(hr)) hr = blur_sprite->put_Brush(output_brush.Get());
        if (SUCCEEDED(hr)) hr = children->InsertAtTop(blur_visual.Get());
        printf("win_round_panel: blur probe overlay attach hr 0x%08lx\n", (unsigned long)hr);
        CHECK(SUCCEEDED(hr), "blur probe effect overlay attached");

        if (SUCCEEDED(hr)) {
          wait_commit("overlay");
          Shot shot = {};
          int read_ok = shot_take(&shot, bx, by, bw, bh);
          CHECK(read_ok, "blur probe screen captured");
          if (read_ok) {
            const int mid = bw / 2;
            const int xs[] = {2, 20, 44, 64, 76, 80, 84, 96, 116, 140, 157};
            printf("win_round_panel: blur probe luma row y=%d:", bh / 2);
            for (int x : xs) printf(" x%d=%.1f", x, shot_luma(&shot, bx + x, ry));
            printf("\n");
            shot_say(&shot, bx + 2, ry, "blur probe left edge");
            shot_say(&shot, bx + mid, ry, "blur probe step center");
            shot_say(&shot, bx + bw - 3, ry, "blur probe right edge");

            double left_edge = shot_luma(&shot, bx + 2, ry);
            double left_mid = shot_luma(&shot, bx + mid - 4, ry);
            double right_mid = shot_luma(&shot, bx + mid + 4, ry);
            double right_edge = shot_luma(&shot, bx + bw - 3, ry);
            CHECK(left_edge < 45.0, "blur probe left edge stays dark");
            CHECK(left_mid > 60.0 && left_mid < 195.0, "blur mixes white into pixels left of step");
            CHECK(right_mid > 60.0 && right_mid < 195.0, "blur mixes black into pixels right of step");
            CHECK(right_mid > left_mid, "blur transitions upward across black|white step");
            CHECK(right_edge > 210.0, "hard border mode keeps white right edge bright (no transparent bleed)");
            free(shot.px);
          }
        }
      }
    }

    if (comp_target) {
      comp_target->put_Root(nullptr);
      ComPtr<foundation::IClosable> close;
      if (SUCCEEDED(comp_target.As(&close))) close->Close();
    }
    if (probe) DestroyWindow(probe);
    if (bg) DestroyWindow(bg);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    UnregisterClassW(bg_wc.lpszClassName, bg_wc.hInstance);
  }
  RoUninitialize();
}

int main(int argc, char **argv) {
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  if (argc == 7 && strcmp(argv[1], "--under") == 0) {
    wchar_t ready[96], click[96];
    swprintf(ready, 96, L"%hs", argv[6]);
    ready[95] = 0;
    swprintf(click, 96, L"%hs_click", argv[6]);
    click[95] = 0;
    return run_under(atoi(argv[2]), atoi(argv[3]), atoi(argv[4]), atoi(argv[5]), ready, click);
  }
  if (argc == 2 && strcmp(argv[1], "--exit-shutdown") == 0) return run_exit_shutdown();
  log_transparency_policy();
  // (before any skip: on every Windows the test runs on)
  test_exit_shutdown();
  test_thread_exit();
  double t0 = now_ms();
  uint32_t build = os_build();
  const char *req = getenv("INVAR_REQUIRE_ROUND_PANEL");
  int require = req && *req == '1';
  HDESK input_desk = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
  if (!input_desk) {
    printf("win_round_panel: no interactive desktop (err %lu): real panel skipped\n", GetLastError());
    if (require) CHECK(0, "an interactive desktop to read");
    return failed;
  }
  CloseDesktop(input_desk);
  test_inset_border(build);
  if (!mb_win_backdrop_build_supported(10u, build, 0)) {
    printf("win_round_panel: build %u has no system backdrop (before 22621): real panel skipped\n", build);
    return failed;
  }

  // (placed at the work area's bottom right, away from the other tests' windows at the top left)
  RECT work;
  SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
  const int pw = 240, ph = 160, margin = 60;
  int px = work.right - pw - margin - 40, py = work.bottom - ph - margin - 40;
  printf("win_round_panel: build %u, work area %ldx%ld, panel %dx%d at (%d,%d)\n", build, work.right - work.left,
         work.bottom - work.top, pw, ph, px, py);

  // the other process's window under it
  char evt_name[64];
  snprintf(evt_name, sizeof evt_name, "Local\\invar_round_panel_%lu", (unsigned long)GetCurrentProcessId());
  wchar_t ready_w[96], click_w[96];
  swprintf(ready_w, 96, L"%hs", evt_name);
  swprintf(click_w, 96, L"%hs_click", evt_name);
  HANDLE ready = CreateEventW(NULL, TRUE, FALSE, ready_w);
  HANDLE click_evt = CreateEventW(NULL, TRUE, FALSE, click_w);
  CHECK(ready && click_evt, "events made");
  char exe[MAX_PATH];
  GetModuleFileNameA(NULL, exe, MAX_PATH);
  char cmd[MAX_PATH + 160];
  snprintf(cmd, sizeof cmd, "\"%s\" --under %d %d %d %d %s", exe, px - margin, py - margin, pw + 2 * margin,
           ph + 2 * margin, evt_name);
  STARTUPINFOA si;
  PROCESS_INFORMATION pi;
  memset(&si, 0, sizeof si);
  memset(&pi, 0, sizeof pi);
  si.cb = sizeof si;
  BOOL spawned = CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi);
  CHECK(spawned, "the other process started");
  if (!spawned) return failed;
  CHECK(WaitForSingleObject(ready, 5000) == WAIT_OBJECT_0, "the other process's window shown");
  under_h = FindWindowW(L"InvarRoundPanelUnder", NULL);
  CHECK(under_h != NULL, "the other process's window found");

  // the panel, as win_open makes `{"panel":true,"borderless":true,"clear":true,"cornerRadius":12}`
  WNDCLASSW wc;
  memset(&wc, 0, sizeof wc);
  wc.lpfnWndProc = panel_proc;
  wc.hInstance = GetModuleHandleW(NULL);
  wc.lpszClassName = L"InvarRoundPanel";
  RegisterClassW(&wc);
  const double radius_pt = 12.0;
  DWORD ex = (DWORD)mb_win_toplevel_ex_style_rounded(1, 1, 1, 1, radius_pt) | WS_EX_NOACTIVATE;
  memset(&panel, 0, sizeof panel);
  panel.h = CreateWindowExW(ex, wc.lpszClassName, L"", WS_POPUP, px, py, pw, ph, NULL, NULL, wc.hInstance, NULL);
  CHECK(panel.h != NULL, "panel made");
  if (!panel.h) {
    PostMessageW(under_h, WM_CLOSE, 0, 0);
    return failed;
  }
  HRESULT early = enable_host_brush(panel.h);
  printf("win_round_panel: early host brush hr 0x%08lx\n", (unsigned long)early);
  CHECK(SUCCEEDED(early), "host backdrop enabled before target creation");
  panel.no_redir = (ex & WS_EX_NOREDIRECTIONBITMAP) != 0;
  panel.corner_hit_r = mb_win_corner_reported((int)build, 1, 0, 0, radius_pt, 1);
  CHECK(panel.no_redir && panel.corner_hit_r == radius_pt, "composed panel uses exact radius");
  RECT client;
  CHECK(GetClientRect(panel.h, &client) && client.right - client.left == pw && client.bottom - client.top == ph,
        "full requested client size");
  CHECK(SendMessageW(panel.h, WM_NCHITTEST, 0, MAKELPARAM(px + 1, py + ph / 2)) == HTCLIENT,
        "the client extends to the edge without a resize handle");
  double k = GetDpiForWindow(panel.h) / 96.0;
  float radius_px = (float)(panel.corner_hit_r * k);
  Gpu g;
  CHECK(gpu_make(&g, panel.h, pw, ph, radius_px), "panel's clipped upper target presented");
  CHECK(mb_win_corner_reported((int)build, 1, 0, 0, radius_pt, 1) * 1.5 == 18.0, "12 points at 144 DPI");
  CHECK(mb_win_corner_reported((int)build, 1, 1, 0, radius_pt, 1) == 0.0, "maximized panel is square");
  CHECK(mb_win_corner_reported((int)build, 1, 0, 1, radius_pt, 1) == 0.0, "full-screen panel is square");
  CHECK(mb_win_corner_reported((int)build, 1, 0, 0, radius_pt, 0) == 0.0, "uncomposed panel is square");
  emergency_fallback = 1;
  mb_win_panel_backdrop_invalidate_support();
  CHECK(!mb_win_panel_backdrop_supported(), "emergency software fallback disables the lower material");
  emergency_fallback = 0;
  CHECK(!mb_win_panel_backdrop_supported(), "the answer is kept until the host says something changed");
  mb_win_panel_backdrop_invalidate_support();
  supported = mb_win_panel_backdrop_supported();
  CHECK(mb_win_panel_backdrop_supported() == supported, "a kept answer is the same");
  emergency_fallback = 1;
  panel_dev_gen++;
  CHECK(!mb_win_panel_backdrop_supported(), "device generation bump invalidates support cache on WARP fallback");
  emergency_fallback = 0;
  panel_dev_gen++;
  CHECK(mb_win_panel_backdrop_supported() == supported, "device generation bump invalidates support cache on recovery");
  int mode = mb_win_backdrop_mode(1, 1, radius_pt, 1, SUCCEEDED(early) && supported);
  CHECK(mode == (supported ? 2 : 0), "a rounded panel never gets a window-wide backdrop");
  CHECK(!software_adapter || !supported, "the basic display adapter cannot sample a backdrop");
  printf("win_round_panel: software adapter %d, production support %d, mode %d\n", software_adapter, supported, mode);
  if (!supported) {
    int attached = mb_win_panel_backdrop_set(panel.h, pw, ph, radius_px, 1);
    printf("win_round_panel: production set %d, status %d\n", attached, mb_win_panel_backdrop_status(panel.h));
    CHECK(!attached && mb_win_panel_backdrop_status(panel.h) == -1, "unsupported material leaves no lower visual");
  }
  ShowWindow(panel.h, SW_SHOWNOACTIVATE);
  SetWindowPos(panel.h, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  RAWINPUTDEVICE rid = {0x01, 0x02, RIDEV_INPUTSINK, panel.h};
  CHECK(RegisterRawInputDevices(&rid, 1, sizeof rid), "raw mouse input sink");
  // (the pointer away from both windows to begin with)
  mouse_move_to(px - margin - 20, py - margin - 20);
  for (int i = 0; i < 6; i++) {
    DwmFlush();
    pump_for(50);
  }
  int rpx = (int)(radius_px + 0.5f);
  printf("win_round_panel: scale %.2f, clip radius %.2f px, upper target ready in %.0f ms\n",
         k, radius_px, now_ms() - t0);

  // A measures the upper clip after any production refusal. B exercises the real lower tree even
  // on software, using only the test entry in that case.
  printf("win_round_panel: B uses %s entry\n", supported ? "production" : "unchecked test");
  const char *stages[] = {"A upper only", "B both taking clicks", "B both click-through"};
  Reading normal[2] = {};
  for (int pass = 0; pass < 3; pass++) {
    if (pass == 1) {
      CHECK(attach_backdrop(panel.h, pw, ph, radius_px), "host backdrop attached and ready");
    } else if (pass == 2) {
      // (click-through as it is while the pointer is at a corner: its pixels must not change)
      CHECK(pointer_to(px + 1, py + 1, 1), "pointer at the corner: panel click-through");
    }
    Reading rd[2] = {};
    int read_ok = 1;
    for (int white = 0; white < 2; white++) {
      under_colour_set(white);
      char label[96];
      snprintf(label, sizeof label, "win_round_panel: %s over %s", stages[pass], white ? "white" : "black");
      read_ok &= read_panel(&rd[white], px, py, pw, ph, rpx, label);
    }
    CHECK(read_ok, "screen read back");
    if (!read_ok) break;
    printf("win_round_panel: %s inside black %.1f white %.1f delta %.1f\n",
           stages[pass], rd[0].inside, rd[1].inside, rd[1].inside - rd[0].inside);
    if (pass == 0 || supported)
      CHECK(rd[1].inside - rd[0].inside >= 80.0, "the production panel shows the changing background");
    double lo_out = rd[0].outside, hi_out = rd[1].outside;
    CHECK(lo_out < 40.0 && hi_out > 215.0, "the window under the panel reads black then white");
    for (int white = 0; white < 2; white++) {
      for (int c = 0; c < 4; c++) {
        // 1: the outside of each corner shows what is under it, as a point off the panel does
        CHECK(absd(rd[white].corner[c] - rd[white].outside) <= 12.0, "no material beyond the rounded clip");
      }
      if (pass == 1) normal[white] = rd[white];
      if (pass == 2) {
        for (int y = 0; y < 14; ++y)
          for (int x = 0; x < 14; ++x)
            CHECK(absd(normal[white].patch[y][x] - rd[white].patch[y][x]) <= 3.0,
                  "click-through preserves each corner pixel");
        CHECK(absd(normal[white].inside - rd[white].inside) <= 3.0, "click-through preserves the interior");
        for (int i = 0; i < rd[white].diag_n; i++)
          CHECK(absd(normal[white].diag[i] - rd[white].diag[i]) <= 3.0, "click-through preserves the arc");
      }
      CHECK(absd(rd[white].inside - rd[white].outside) >= 20.0, "the panel itself shows over what is under it");
      CHECK(absd(rd[white].edge_mid - rd[white].inside) <= 40.0, "the panel's straight edge is not cut");
    }
    // 2: the arc antialiased: between the corner and the inside, over the background with the most contrast, a
    // pixel neither (more than 12% of the way from each)
    int best = absd(rd[1].inside - rd[1].outside) > absd(rd[0].inside - rd[0].outside) ? 1 : 0;
    double a = rd[best].outside, b = rd[best].inside, span = absd(b - a);
    int between = 0;
    for (int i = 0; i < rd[best].diag_n; i++) {
      double t = (rd[best].diag[i] - a) / (b - a);
      if (span >= 20.0 && t > 0.12 && t < 0.88) between++;
    }
    int arc = 0;
    for (int y = 0; y < 14; ++y) {
      for (int x = 0; x < 14; ++x) {
        double dx = radius_px - x - 0.5, dy = radius_px - y - 0.5;
        if (dx < 0 || dy < 0 || absd(sqrt(dx * dx + dy * dy) - radius_px) > 1.0) continue;
        double t = (rd[best].patch[y][x] - a) / (b - a);
        if (span >= 20.0 && t > 0.12 && t < 0.88) arc++;
      }
    }
    printf("win_round_panel: %s intermediate pixels diagonal %d, arc %d (contrast %.0f)\n",
           stages[pass], between, arc, span);
    CHECK(between >= 1, "the diagonal crosses an antialiased edge");
    CHECK(arc >= 1, "the 14x14 corner contains a partially covered arc pixel");
  }

  // 3: clicks at the outside of a corner reach the other process's window; inside the panel, the panel's
  int under_took = 0, panel_took = 0;
  CHECK(pointer_to(px + 1, py + 1, 1), "pointer at the top left corner's outside: click-through");
  click_here(click_evt, &under_took, &panel_took);
  printf("win_round_panel: click at the top left corner's outside: under %d, panel %d\n", under_took, panel_took);
  CHECK(under_took && !panel_took, "a click at the corner's outside reaches the other process's window");
  CHECK(pointer_to(px + pw - 2, py + ph - 2, 1), "pointer at the bottom right corner's outside: click-through");
  click_here(click_evt, &under_took, &panel_took);
  printf("win_round_panel: click at the bottom right corner's outside: under %d, panel %d\n", under_took, panel_took);
  CHECK(under_took && !panel_took, "a click at the other corner's outside reaches the other process's window");
  CHECK(pointer_to(px + pw / 2, py + ph / 2, 0), "pointer inside the panel: it takes clicks");
  click_here(click_evt, &under_took, &panel_took);
  printf("win_round_panel: click inside the panel: under %d, panel %d\n", under_took, panel_took);
  CHECK(!under_took && panel_took, "a click inside the panel is the panel's");
  CHECK(pointer_to(px + 2 * rpx, py, 0), "pointer on the straight top edge: it takes clicks");
  // (off the panel altogether its styles stay as they are: nothing there to pass through)
  int flips = panel.style_flips;
  CHECK(pointer_to(px - margin / 2, py - margin / 2, 0), "pointer off the panel: no click-through style");
  CHECK(panel.style_flips == flips, "no style change while the pointer is off the panel");
  printf("win_round_panel: style flips %d, total %.0f ms\n", panel.style_flips, now_ms() - t0);

  mb_win_panel_backdrop_release(panel.h);
  CHECK(mb_win_panel_backdrop_status(panel.h) == -1, "lower target released");
  mb_win_panel_backdrop_release(panel.h);
  CHECK(mb_win_panel_backdrop_status(panel.h) == -1, "release is idempotent");
  CHECK(attach_backdrop(panel.h, pw, ph, radius_px), "reopen the lower target on the same HWND");
  mb_win_panel_backdrop_release(panel.h);
  CHECK(mb_win_panel_backdrop_status(panel.h) == -1, "reopened lower target released");
  {
    double rect_start = now_ms();
    int attached_rect = supported
                            ? mb_win_panel_backdrop_set_rect(panel.h, pw, ph, 12.0f, 12.0f, (float)(pw - 24),
                                                             (float)(ph - 24), radius_px, 1)
                            : mb_win_panel_backdrop_set_rect_unchecked(panel.h, pw, ph, 12.0f, 12.0f, (float)(pw - 24),
                                                                       (float)(ph - 24), radius_px);
    CHECK(attached_rect != 0, "clipped inset lower target attached");
    while (mb_win_panel_backdrop_status(panel.h) == 0 && now_ms() - rect_start < 3000.0) pump_for(10);
    CHECK(mb_win_panel_backdrop_status(panel.h) == 1, "clipped inset lower target ready");
    mb_win_panel_backdrop_resize_rect(panel.h, pw, ph, 8.0f, 8.0f, (float)(pw - 16), (float)(ph - 16),
                                      radius_px * 0.5f);
    CHECK(mb_win_panel_backdrop_status(panel.h) >= 0, "clipped inset lower target survives resize_rect");
    CHECK(mb_win_panel_backdrop_set_rect_unchecked(panel.h, pw, ph, INFINITY, 0.0f, 100.0f, 100.0f, 8.0f) == 0,
          "non-finite rect geometry rejected");
    CHECK(mb_win_panel_backdrop_status(panel.h) == 1, "rejected non-finite rect preserves existing lower target");
    mb_win_panel_backdrop_release(panel.h);
    CHECK(mb_win_panel_backdrop_status(panel.h) == -1, "clipped inset lower target released");
  }
  printf("win_round_panel: release and reopen checks complete after %.0f ms\n", now_ms() - t0);
  CHECK(SUCCEEDED(mb_win_panel_clip(g.dcomp, g.visual, &g.clip, pw, ph, 0.0f)) && !g.clip, "upper clip released");
  gpu_free(&g);
  DestroyWindow(panel.h);
  panel.h = NULL;
  PostMessageW(under_h, WM_CLOSE, 0, 0);
  WaitForSingleObject(pi.hProcess, 3000);
  DWORD code = 1;
  GetExitCodeProcess(pi.hProcess, &code);
  CHECK(code == 0, "the other process ended cleanly");
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  CloseHandle(ready);
  CloseHandle(click_evt);
  test_backdrop_effect(px + (pw - 160) / 2, py + (ph - 120) / 2);
  if (!failed) printf("win_round_panel: ok\n");
  return failed;
}
