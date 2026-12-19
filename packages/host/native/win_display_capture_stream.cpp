// Windows Graphics Capture. The worker owns the WinRT session and holds one frame
// until the render thread has submitted its draw. Only an integer crosses the
// window queue. Stopping or replacing a worker invalidates its queued calls.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d11.h>
#include <roapi.h>
#include <wrl.h>
#include <wrl/wrappers/corewrappers.h>
#include <windows.graphics.capture.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <memory>
#include <stdio.h>
#include "win_display_capture_stream.h"
#include "win_capture_owner.h"
#include "win_render.h"
#include "post_api.h"
#include "display_capture_math.h"

#pragma comment(lib, "runtimeobject.lib")

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011u
#endif

namespace display_stream {
using Microsoft::WRL::Callback;
using Microsoft::WRL::ClassicCom;
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::FtmBase;
using Microsoft::WRL::Implements;
using Microsoft::WRL::RuntimeClassFlags;
using Microsoft::WRL::Wrappers::HStringReference;
namespace wf = ABI::Windows::Foundation;
namespace gfx = ABI::Windows::Graphics;
namespace cap = ABI::Windows::Graphics::Capture;
namespace dx = ABI::Windows::Graphics::DirectX;

using FrameArrivedHandler = wf::ITypedEventHandler<cap::Direct3D11CaptureFramePool *, IInspectable *>;
using ItemClosedHandler = wf::ITypedEventHandler<cap::GraphicsCaptureItem *, IInspectable *>;

static void log_capture_hr(const char *step, HRESULT hr) {
  fprintf(stderr, "win: display capture: %s failed hr=0x%08lx\n", step, (unsigned long)hr);
}

// scRGB 1.0 is 80 nits. The system reports SDR white in thousandths of that.
static double white_gain(ULONG level) { return level ? 1000.0 / level : 1.0; }

static double monitor_gain(HMONITOR monitor) {
  MONITORINFOEXW info = {};
  info.cbSize = sizeof info;
  UINT32 np = 0, nm = 0;
  if (!GetMonitorInfoW(monitor, &info) ||
      GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm) != ERROR_SUCCESS) return 1.0;
  std::unique_ptr<DISPLAYCONFIG_PATH_INFO[]> paths(new (std::nothrow) DISPLAYCONFIG_PATH_INFO[np]);
  std::unique_ptr<DISPLAYCONFIG_MODE_INFO[]> modes(new (std::nothrow) DISPLAYCONFIG_MODE_INFO[nm]);
  if (!paths || !modes || QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths.get(), &nm, modes.get(), NULL))
    return 1.0;
  for (UINT32 i = 0; i < np; ++i) {
    const auto &p = paths[i];
    DISPLAYCONFIG_SOURCE_DEVICE_NAME name = {};
    name.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof name, p.sourceInfo.adapterId, p.sourceInfo.id};
    if (DisplayConfigGetDeviceInfo(&name.header) || _wcsicmp(info.szDevice, name.viewGdiDeviceName)) continue;
    DISPLAYCONFIG_SDR_WHITE_LEVEL white = {};
    white.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL, sizeof white, p.targetInfo.adapterId, p.targetInfo.id};
    if (!DisplayConfigGetDeviceInfo(&white.header)) return white_gain(white.SDRWhiteLevel);
  }
  return 1.0;
}

template<class T> static void close_object(ComPtr<T> &object) {
  ComPtr<wf::IClosable> closable;
  if (object && SUCCEEDED(object.As(&closable))) closable->Close();
  object.Reset();
}

struct Feed {
  HANDLE stop = CreateEventW(NULL, TRUE, FALSE, NULL);
  HANDLE arrived = CreateEventW(NULL, FALSE, FALSE, NULL);
  HANDLE closed = CreateEventW(NULL, TRUE, FALSE, NULL);
  HANDLE drawn = CreateEventW(NULL, FALSE, FALSE, NULL);
  HMONITOR monitor;
  int fps, dim, ticket;
  uint64_t generation;
  ComPtr<ID3D11Device> device;
  // Published with InterlockedExchange. Not touched again until drawn or cancelled.
  volatile LONG ready = 0;
  ComPtr<ID3D11ShaderResourceView> view;
  int32_t width, height;
  double gain;
  bool gen_logged = false;
  ~Feed() {
    for (HANDLE h : {stop, arrived, closed, drawn}) if (h) CloseHandle(h);
  }
};

struct Stream {
  int handle, layer, fps, dim, mips;
  int32_t surface_wid;
  HWND owner;
  DWORD owner_tid;
  HMONITOR monitor;
  DWORD previous_affinity;
  std::shared_ptr<Feed> feed;
};

// Render thread only. Separate ids for the public stream and each device lifetime.
static Stream streams[MB_CAPTURE_MAX_INFLIGHT];
static int serial;
static int next_id() {
  // Never let an old ticket refer to a later stream.
  return serial < INT_MAX ? ++serial : 0;
}

static void detach(Stream &s) {
  if (s.feed) SetEvent(s.feed->stop);
  s.feed.reset();
}

static void finish(Stream &s) {
  detach(s);
  HWND owner = s.owner;
  DWORD previous = s.previous_affinity;
  s = {};
  for (auto &other : streams) if (other.handle && other.owner == owner) return;
  if (IsWindow(owner)) {
    DWORD current = WDA_NONE;
    BOOL ok = GetWindowDisplayAffinity(owner, &current);
    if (mb_win_capture_should_restore_affinity(ok ? 1 : 0, current, previous)) {
      SetWindowDisplayAffinity(owner, previous);
    }
  }
}

static void report(Stream &s, int w, int h) {
  char json[160];
  int n = snprintf(json, sizeof json,
                   "{\"display_capture_stream\":{\"id\":%d,\"layer\":%d,\"ok\":%s,\"w\":%d,\"h\":%d}}",
                   s.handle, s.layer, w ? "true" : "false", w, h);
  if (n > 0 && (size_t)n < sizeof json) mb_post("system", json, (size_t)n, NULL, 0);
  if (!w) finish(s);
}

static void deliver(void *arg) {
  for (auto &s : streams) {
    auto f = s.feed;
    if (!f || f->ticket != (intptr_t)arg) continue;
    LONG state = InterlockedExchange(&f->ready, 0);
    // A retiring device can fail before its loss hook detaches the feed.
    // Leave the stream handle alive for the restore hook.
    if (!state) return;
    uint64_t cur_gen = mb_render_device_gen();
    if (f->generation != cur_gen) {
      if (!f->gen_logged) {
        f->gen_logged = true;
        fprintf(stderr, "win: display capture: deliver skipped (device gen mismatch feed=%llu cur=%llu)\n",
                (unsigned long long)f->generation, (unsigned long long)cur_gen);
      }
      return;
    }
    if (s.owner_tid && !mb_win_capture_owner_still_valid(s.owner, s.owner_tid)) {
      report(s, 0, 0);
      return;
    }
    bool ok = false;
    if (state > 0) {
      ok = mb_render_capture_frame(s.layer, f->width, f->height, s.mips, f->gain, f->view.Get()) != 0;
      if (!ok) {
        fprintf(stderr, "win: display capture: mb_render_capture_frame failed (id=%d layer=%d w=%d h=%d)\n",
                s.handle, s.layer, f->width, f->height);
      }
    }
    // Drawing can itself rebuild the device and replace this worker.
    if (s.feed != f) return;
    if (ok) {
      report(s, f->width, f->height);
      SetEvent(f->drawn);
    } else {
      report(s, 0, 0);
    }
    return;
  }
}

static bool publish(Feed &f, LONG state) {
  InterlockedExchange(&f.ready, state);
  while (!mb_app_call(deliver, (void *)(intptr_t)f.ticket)) {
    if (WaitForSingleObject(f.stop, 16) != WAIT_TIMEOUT) return false;
  }
  if (state < 0) return false;
  HANDLE waits[] = {f.stop, f.drawn};
  return WaitForMultipleObjects(2, waits, FALSE, INFINITE) == WAIT_OBJECT_0 + 1;
}

struct Session {
  ComPtr<cap::IGraphicsCaptureItem> item;
  ComPtr<cap::IDirect3D11CaptureFramePool> pool;
  ComPtr<cap::IGraphicsCaptureSession> session;
  EventRegistrationToken arrived = {}, closed = {};
  bool has_arrived = false, has_closed = false;
  ~Session() {
    if (has_arrived) pool->remove_FrameArrived(arrived);
    if (has_closed) item->remove_Closed(closed);
    close_object(session);
    close_object(pool);
  }
};

static ComPtr<FrameArrivedHandler> make_frame_arrived_handler(const std::shared_ptr<Feed> &f) {
  return Callback<Implements<RuntimeClassFlags<ClassicCom>, FrameArrivedHandler, FtmBase>>(
      [f](cap::IDirect3D11CaptureFramePool *, IInspectable *) -> HRESULT {
        SetEvent(f->arrived);
        return S_OK;
      });
}

static ComPtr<ItemClosedHandler> make_item_closed_handler(const std::shared_ptr<Feed> &f) {
  return Callback<Implements<RuntimeClassFlags<ClassicCom>, ItemClosedHandler, FtmBase>>(
      [f](cap::IGraphicsCaptureItem *, IInspectable *) -> HRESULT {
        SetEvent(f->closed);
        return S_OK;
      });
}

static bool submit(Feed &f, cap::IDirect3D11CaptureFrame *frame, gfx::SizeInt32 size) {
  ComPtr<dx::Direct3D11::IDirect3DSurface> surface;
  ComPtr<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess> access;
  ComPtr<ID3D11Texture2D> texture;
  if (!mb_capture_fit_dims(size.Width, size.Height, f.dim, &f.width, &f.height)) {
    fprintf(stderr, "win: display capture: invalid frame size %dx%d (max_dim=%d)\n", size.Width, size.Height, f.dim);
    return false;
  }
  HRESULT hr = frame->get_Surface(&surface);
  if (FAILED(hr)) { log_capture_hr("get_Surface", hr); return false; }
  hr = surface.As(&access);
  if (FAILED(hr)) { log_capture_hr("surface.As(IDirect3DDxgiInterfaceAccess)", hr); return false; }
  hr = access->GetInterface(IID_PPV_ARGS(&texture));
  if (FAILED(hr)) { log_capture_hr("GetInterface(ID3D11Texture2D)", hr); return false; }
  hr = f.device->CreateShaderResourceView(texture.Get(), NULL, &f.view);
  if (FAILED(hr)) { log_capture_hr("CreateShaderResourceView", hr); return false; }
  bool ok = publish(f, 1);
  f.view.Reset();
  return ok;
}

static void capture(const std::shared_ptr<Feed> &f) {
  Session s;
  ComPtr<IGraphicsCaptureItemInterop> factory;
  ComPtr<cap::IDirect3D11CaptureFramePoolStatics2> pools;
  ComPtr<IDXGIDevice> dxgi;
  ComPtr<IInspectable> wrapped;
  ComPtr<dx::Direct3D11::IDirect3DDevice> device;
  gfx::SizeInt32 size = {};
  constexpr auto format = dx::DirectXPixelFormat_R16G16B16A16Float;
  HRESULT hr = wf::GetActivationFactory(
      HStringReference(RuntimeClass_Windows_Graphics_Capture_GraphicsCaptureItem).Get(), &factory);
  if (FAILED(hr)) { log_capture_hr("GetActivationFactory(GraphicsCaptureItem)", hr); return; }
  hr = factory->CreateForMonitor(f->monitor, IID_PPV_ARGS(&s.item));
  if (FAILED(hr)) { log_capture_hr("CreateForMonitor", hr); return; }
  hr = s.item->get_Size(&size);
  if (FAILED(hr)) { log_capture_hr("get_Size", hr); return; }
  if (size.Width <= 0 || size.Height <= 0) {
    fprintf(stderr, "win: display capture: invalid item size %dx%d\n", size.Width, size.Height);
    return;
  }
  hr = f->device.As(&dxgi);
  if (FAILED(hr)) { log_capture_hr("device.As(IDXGIDevice)", hr); return; }
  hr = CreateDirect3D11DeviceFromDXGIDevice(dxgi.Get(), &wrapped);
  if (FAILED(hr)) { log_capture_hr("CreateDirect3D11DeviceFromDXGIDevice", hr); return; }
  hr = wrapped.As(&device);
  if (FAILED(hr)) { log_capture_hr("wrapped.As(IDirect3DDevice)", hr); return; }
  hr = wf::GetActivationFactory(
      HStringReference(RuntimeClass_Windows_Graphics_Capture_Direct3D11CaptureFramePool).Get(), &pools);
  if (FAILED(hr)) { log_capture_hr("GetActivationFactory(Direct3D11CaptureFramePool)", hr); return; }
  hr = pools->CreateFreeThreaded(device.Get(), format, 2, size, &s.pool);
  if (FAILED(hr)) { log_capture_hr("CreateFreeThreaded", hr); return; }
  hr = s.pool->CreateCaptureSession(s.item.Get(), &s.session);
  if (FAILED(hr)) { log_capture_hr("CreateCaptureSession", hr); return; }

  ComPtr<cap::IGraphicsCaptureSession2> cursor;
  if (SUCCEEDED(s.session.As(&cursor))) cursor->put_IsCursorCaptureEnabled(false);
#if WINDOWS_FOUNDATION_UNIVERSALAPICONTRACT_VERSION >= 0xc0000
  // Windows may retain the border when borderless capture has not been granted.
  ComPtr<cap::IGraphicsCaptureSession3> border;
  if (SUCCEEDED(s.session.As(&border))) border->put_IsBorderRequired(false);
#endif
  auto ready = make_frame_arrived_handler(f);
  auto gone = make_item_closed_handler(f);
  if (!ready || !gone) {
    fprintf(stderr, "win: display capture: make_*_handler allocation failed\n");
    return;
  }
  hr = s.pool->add_FrameArrived(ready.Get(), &s.arrived);
  if (FAILED(hr)) { log_capture_hr("add_FrameArrived", hr); return; }
  s.has_arrived = true;
  hr = s.item->add_Closed(gone.Get(), &s.closed);
  if (FAILED(hr)) { log_capture_hr("add_Closed", hr); return; }
  s.has_closed = true;
  if (WaitForSingleObject(f->stop, 0) != WAIT_TIMEOUT) return;
  hr = s.session->StartCapture();
  if (FAILED(hr)) { log_capture_hr("StartCapture", hr); return; }

  HANDLE waits[] = {f->stop, f->closed, f->arrived};
  LARGE_INTEGER freq, now;
  QueryPerformanceFrequency(&freq);
  LONGLONG next = 0, refresh = 0;
  while (WaitForMultipleObjects(3, waits, FALSE, INFINITE) == WAIT_OBJECT_0 + 2) {
    QueryPerformanceCounter(&now);
    if (now.QuadPart < next) {
      DWORD delay = (DWORD)(((next - now.QuadPart) * 1000 + freq.QuadPart - 1) / freq.QuadPart);
      if (WaitForMultipleObjects(2, waits, FALSE, delay) != WAIT_TIMEOUT) return;
    }
    // Consume the newest of the two queued frames. Release the other immediately.
    ComPtr<cap::IDirect3D11CaptureFrame> frame;
    for (int i = 0; i < 2; ++i) {
      ComPtr<cap::IDirect3D11CaptureFrame> newer;
      hr = s.pool->TryGetNextFrame(&newer);
      if (FAILED(hr)) { log_capture_hr("TryGetNextFrame", hr); return; }
      if (!newer) break;
      close_object(frame);
      frame = newer;
    }
    if (!frame) continue;
    gfx::SizeInt32 content = {};
    hr = frame->get_ContentSize(&content);
    if (FAILED(hr)) { log_capture_hr("get_ContentSize", hr); return; }
    if (size.Width != content.Width || size.Height != content.Height) {
      close_object(frame);
      if (content.Width <= 0 || content.Height <= 0) {
        fprintf(stderr, "win: display capture: invalid content size %dx%d\n", content.Width, content.Height);
        return;
      }
      hr = s.pool->Recreate(device.Get(), format, 2, content);
      if (FAILED(hr)) { log_capture_hr("Recreate", hr); return; }
      size = content;
      refresh = 0;
      continue;
    }
    QueryPerformanceCounter(&now);
    if (now.QuadPart >= refresh) {
      f->gain = monitor_gain(f->monitor);
      refresh = now.QuadPart + freq.QuadPart;
    }
    next = now.QuadPart + freq.QuadPart / f->fps;
    bool ok = submit(*f, frame.Get(), size);
    close_object(frame);
    if (!ok) return;
  }
}

static DWORD WINAPI worker(void *arg) {
  std::unique_ptr<std::shared_ptr<Feed>> owner(static_cast<std::shared_ptr<Feed> *>(arg));
  auto &f = *owner;
  HRESULT hr = RoInitialize(RO_INIT_MULTITHREADED);
  if (SUCCEEDED(hr)) {
    capture(f);
    RoUninitialize();
  } else {
    log_capture_hr("RoInitialize", hr);
  }
  if (WaitForSingleObject(f->stop, 0) == WAIT_TIMEOUT) publish(*f, -1);
  return 0;
}

static bool launch(Stream &s) {
  auto f = std::make_shared<Feed>();
  f->device.Attach(static_cast<ID3D11Device *>(mb_render_device_acquire(&f->generation)));
  f->monitor = s.monitor;
  f->fps = s.fps;
  f->dim = s.dim;
  f->ticket = next_id();
  if (!f->stop || !f->closed || !f->arrived || !f->drawn || !f->device || !f->ticket) return false;
  // WGC and the renderer share this device, including after recovery.
  ComPtr<ID3D10Multithread> mt;
  if (FAILED(f->device.As(&mt))) return false;
  mt->SetMultithreadProtected(TRUE);
  auto arg = new (std::nothrow) std::shared_ptr<Feed>(f);
  if (!arg) return false;
  HANDLE thread = CreateThread(NULL, 0, worker, arg, 0, NULL);
  if (!thread) {
    delete arg;
    return false;
  }
  CloseHandle(thread);
  s.feed = f;
  return true;
}

static void device_changed(int restored) {
  for (auto &s : streams) {
    if (!s.handle) continue;
    if (!restored) detach(s);
    else if (!s.feed && !launch(s)) report(s, 0, 0);
  }
}
} // namespace display_stream

extern "C" int mb_capture_streaming(int32_t layer) {
  for (auto &s : display_stream::streams) if (s.handle && s.layer == layer) return 1;
  return 0;
}

extern "C" int32_t mb_capture_start_ex(int32_t surface_wid, HWND owner, DWORD owner_tid, HMONITOR monitor,
                                       int32_t layer, int32_t fps, int32_t dim, int32_t mips) {
  using namespace display_stream;
  if (!owner || !monitor || layer <= 0 || fps <= 0 || dim < 0 || mb_capture_streaming(layer)) return 0;
  for (auto &s : streams) {
    if (s.handle) continue;
    DWORD previous = WDA_NONE;
    // The affinity query can fail for a non-layered window. Setting the
    // exclusion on our own top-level window must still succeed.
    GetWindowDisplayAffinity(owner, &previous);
    if (previous != WDA_EXCLUDEFROMCAPTURE && !SetWindowDisplayAffinity(owner, WDA_EXCLUDEFROMCAPTURE)) {
      DWORD err = GetLastError();
      const int is_layered_embed =
          owner_tid != 0 && ((GetWindowLongPtrW(owner, GWL_EXSTYLE) & WS_EX_LAYERED) != 0);
      fprintf(stderr,
              "display capture: stream not started: SetWindowDisplayAffinity failed on the owner window (error %lu)%s\n",
              (unsigned long)err,
              is_layered_embed
                  ? " (the embedded owner is a layered window: observed on build 20348, call SetLayeredWindowAttributes on it before starting the stream)"
                  : "");
      return 0;
    }
    for (auto &other : streams) if (other.handle && other.owner == owner) previous = other.previous_affinity;
    s = {next_id(), layer, fps, dim, mips, surface_wid, owner, owner_tid, monitor, previous, {}};
    if (!s.handle || !launch(s)) {
      finish(s);
      return 0;
    }
    mb_render_set_capture_device_hook(device_changed);
    return s.handle;
  }
  return 0;
}

extern "C" int32_t mb_capture_start(HWND owner, HMONITOR monitor, int32_t layer, int32_t fps, int32_t dim, int32_t mips) {
  return mb_capture_start_ex(-1, owner, 0, monitor, layer, fps, dim, mips);
}

static int64_t wgc_qpc_us(LARGE_INTEGER t0, LARGE_INTEGER t1, LARGE_INTEGER freq) {
  if (freq.QuadPart <= 0) return 0;
  return (int64_t)((t1.QuadPart - t0.QuadPart) * 1000000LL / freq.QuadPart);
}

static volatile LONG wgc_cached = -1;
static volatile LONG wgc_helper_state = 0;
static HANDLE mut_done_event = NULL;

extern "C" int32_t mb_capture_wgc_cached(void) {
  return (int32_t)InterlockedCompareExchange(&wgc_cached, -1, -1);
}

static void cancel_all_streams_unsupported(void *) {
  for (auto &s : display_stream::streams) {
    if (s.handle) display_stream::report(s, 0, 0);
  }
}

namespace display_stream {
// The check itself, shared by the helper thread and the synchronous fallback. Fills the three step timings and
// results; the caller owns `statics` and `did_ro`, so it decides when the factory and the runtime are given back.
static int32_t wgc_run_check(MbWgcSupportedTrace &tr, int32_t test_delay_ms,
                             ComPtr<cap::IGraphicsCaptureSessionStatics> &statics, bool &did_ro) {
  LARGE_INTEGER freq = {0}, t0 = {0}, t1 = {0}, t2 = {0}, t3 = {0};
  QueryPerformanceFrequency(&freq);
  QueryPerformanceCounter(&t0);
  HRESULT hr_ro = RoInitialize(RO_INIT_MULTITHREADED);
  QueryPerformanceCounter(&t1);
  tr.ro_init_us = wgc_qpc_us(t0, t1, freq);
  tr.ro_init_hr = (uint32_t)hr_ro;
  did_ro = SUCCEEDED(hr_ro);
  if (test_delay_ms > 0) {
    Sleep((DWORD)test_delay_ms);
    QueryPerformanceCounter(&t1); // the injected delay belongs to no step
  }
  HRESULT hr_fac = wf::GetActivationFactory(
      HStringReference(RuntimeClass_Windows_Graphics_Capture_GraphicsCaptureSession).Get(), &statics);
  QueryPerformanceCounter(&t2);
  tr.factory_us = wgc_qpc_us(t1, t2, freq);
  tr.factory_hr = (uint32_t)hr_fac;
  int32_t ok = 0;
  if (SUCCEEDED(hr_fac) && statics) {
    boolean supported = FALSE;
    HRESULT hr_sup = statics->IsSupported(&supported);
    QueryPerformanceCounter(&t3);
    tr.did_is_supported = 1;
    tr.is_supported_us = wgc_qpc_us(t2, t3, freq);
    tr.is_supported_hr = (uint32_t)hr_sup;
    if (SUCCEEDED(hr_sup) && supported) ok = 1;
  }
  return ok;
}

static void wgc_teardown(MbWgcSupportedTrace &tr, ComPtr<cap::IGraphicsCaptureSessionStatics> &statics, bool did_ro) {
  LARGE_INTEGER freq = {0}, t0 = {0}, t1 = {0}, t2 = {0};
  QueryPerformanceFrequency(&freq);
  QueryPerformanceCounter(&t0);
  statics.Reset();
  QueryPerformanceCounter(&t1);
  tr.release_us = wgc_qpc_us(t0, t1, freq);
  if (did_ro) {
    RoUninitialize();
    QueryPerformanceCounter(&t2);
    tr.did_ro_uninit = 1;
    tr.ro_uninit_us = wgc_qpc_us(t1, t2, freq);
  }
}
} // namespace display_stream

static int32_t wgc_probe_sync(MbWgcSupportedTrace *out) {
  using namespace display_stream;
  MbWgcSupportedTrace tr = {};
  tr.ran = 1;
  ComPtr<cap::IGraphicsCaptureSessionStatics> statics;
  bool did_ro = false;
  int32_t ok = wgc_run_check(tr, 0, statics, did_ro);
  wgc_teardown(tr, statics, did_ro);
  if (out) *out = tr;
  InterlockedExchange(&wgc_cached, ok);
  return ok;
}

struct WgcProbeArgs {
  HMODULE mod;
  HANDLE done;
  MbWgcSupportedOpts opts;
};

static void wgc_probe_thread_body(HANDLE done, MbWgcSupportedOpts opts) {
  using namespace display_stream;
  MbWgcSupportedTrace tr = {};
  ComPtr<cap::IGraphicsCaptureSessionStatics> statics;
  bool did_ro = false;
  int32_t ok = wgc_run_check(tr, opts.test_delay_ms, statics, did_ro);
  if (opts.test_force_unsupported) ok = 0;
  InterlockedExchange(&wgc_cached, ok);
  SetEvent(done);
  // Everything a caller waits for is done. Say what the check itself took, then (unsupported) close the streams that
  // were started on the optimistic answer; only then give the factory and the runtime back, so that a slow teardown
  // holds up neither.
  int64_t check_us = tr.ro_init_us + tr.factory_us + tr.is_supported_us;
  if (check_us >= 100000 || opts.force_log) {
    char is_sup_buf[64];
    if (tr.did_is_supported) {
      snprintf(is_sup_buf, sizeof(is_sup_buf), "%lldus hr=0x%08lx",
               (long long)tr.is_supported_us, (unsigned long)tr.is_supported_hr);
    } else {
      snprintf(is_sup_buf, sizeof(is_sup_buf), "skipped");
    }
    fprintf(stderr,
            "window: the display capture support check took %lld ms on a helper thread "
            "(ro_init=%lldus hr=0x%08lx factory=%lldus hr=0x%08lx is_supported=%s)\n",
            (long long)(check_us / 1000),
            (long long)tr.ro_init_us, (unsigned long)tr.ro_init_hr,
            (long long)tr.factory_us, (unsigned long)tr.factory_hr,
            is_sup_buf);
    fflush(stderr);
  }
  if (!ok) {
    ULONGLONG start_ms = GetTickCount64();
    while (!mb_app_call(cancel_all_streams_unsupported, NULL)) {
      if (GetTickCount64() - start_ms >= 5000ULL) break;
      Sleep(16);
    }
  }
  wgc_teardown(tr, statics, did_ro);
}

static DWORD WINAPI wgc_probe_thread(LPVOID param) {
  WgcProbeArgs *args = (WgcProbeArgs *)param;
  HMODULE mod = args->mod;
  HANDLE done = args->done;
  MbWgcSupportedOpts opts = args->opts;
  delete args;
  wgc_probe_thread_body(done, opts);
  if (mod) {
    FreeLibraryAndExitThread(mod, 0);
  }
  return 0;
}

extern "C" int32_t mb_capture_wgc_supported_traced(const MbWgcSupportedOpts *opts, MbWgcSupportedTrace *out) {
  if (out) *out = MbWgcSupportedTrace{};
  LONG prev = InterlockedCompareExchange(&wgc_cached, -1, -1);
  if (prev >= 0) {
    return (int32_t)prev;
  }
  if (InterlockedCompareExchange(&wgc_helper_state, 1, 0) != 0) {
    HANDLE ev_existing = mut_done_event;
    if (ev_existing && WaitForSingleObject(ev_existing, 50) == WAIT_OBJECT_0) {
      LONG now = InterlockedCompareExchange(&wgc_cached, -1, -1);
      return now >= 0 ? (int32_t)now : 1;
    }
    fprintf(stderr, "window: the display capture support check did not answer within 50 ms; assuming supported\n");
    fflush(stderr);
    LONG now = InterlockedCompareExchange(&wgc_cached, -1, -1);
    return now >= 0 ? (int32_t)now : 1;
  }
  // Intentionally kept open for the lifetime of the process: the helper thread may still signal it
  // after this caller times out and returns.
  HANDLE ev = CreateEventW(NULL, TRUE, FALSE, NULL);
  if (!ev) {
    InterlockedExchange(&wgc_helper_state, 0);
    return wgc_probe_sync(out);
  }
  HMODULE mod = NULL;
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (LPCWSTR)(void *)&wgc_probe_thread, &mod)) {
    mod = NULL;
  }
  MbWgcSupportedOpts copy = opts ? *opts : MbWgcSupportedOpts{};
  WgcProbeArgs *args = new (std::nothrow) WgcProbeArgs{mod, ev, copy};
  if (!args) {
    if (mod) FreeLibrary(mod);
    CloseHandle(ev);
    InterlockedExchange(&wgc_helper_state, 0);
    return wgc_probe_sync(out);
  }
  mut_done_event = ev;
  HANDLE th = CreateThread(NULL, 0, wgc_probe_thread, args, 0, NULL);
  if (!th) {
    delete args;
    if (mod) FreeLibrary(mod);
    CloseHandle(ev);
    InterlockedExchange(&wgc_helper_state, 0);
    return wgc_probe_sync(out);
  }
  CloseHandle(th);
  DWORD wr = WaitForSingleObject(ev, 50);
  if (wr == WAIT_OBJECT_0) {
    LONG res = InterlockedCompareExchange(&wgc_cached, -1, -1);
    return res >= 0 ? (int32_t)res : 1;
  }
  fprintf(stderr, "window: the display capture support check did not answer within 50 ms; assuming supported\n");
  fflush(stderr);
  return 1;
}

extern "C" int32_t mb_capture_wgc_supported(void) {
  return mb_capture_wgc_supported_traced(NULL, NULL);
}

extern "C" void mb_host_display_capture_stream_stop(int32_t handle) {
  if (handle > 0) for (auto &s : display_stream::streams) if (s.handle == handle) display_stream::finish(s);
}

extern "C" void mb_capture_window_closed(HWND owner) {
  for (auto &s : display_stream::streams) if (s.handle && (!owner || owner == s.owner)) display_stream::report(s, 0, 0);
}

extern "C" void mb_capture_surface_closed(int32_t surface_wid) {
  for (auto &s : display_stream::streams) {
    if (s.handle && (surface_wid < 0 || s.surface_wid == surface_wid)) display_stream::report(s, 0, 0);
  }
}

extern "C" void mb_capture_check_owners(void) {
  for (auto &s : display_stream::streams) {
    if (!s.handle || !s.owner_tid) continue;
    if (!mb_win_capture_owner_still_valid(s.owner, s.owner_tid)) display_stream::report(s, 0, 0);
  }
}

extern "C" void mb_capture_layer_destroyed(int32_t layer) {
  for (auto &s : display_stream::streams) if (s.handle && s.layer == layer) display_stream::finish(s);
}
