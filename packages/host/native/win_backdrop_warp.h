// Shared Windows compositor-backed desktop backdrop mesh warp (D3D11 + DirectComposition + WGC).
// Included by `packages/host_remote/native/remote_win.cpp` (Windows remote host), which defines
// `static HWND mb_bw_host_window(int32_t wid, DWORD *out_tid)` before including this header.
//
// Zero static imports of d3d11.dll / dxgi.dll / dcomp.dll / dwmapi.dll / combase.dll:
// `combase.dll` is loaded dynamically from System32 for the WGC support check, and `d3d11.dll` /
// `dcomp.dll` are loaded dynamically from System32 ONLY when `mb_backdrop_warp_open_fullscreen`
// actually runs, keeping startup and steady-state browsing free of GPU driver overhead.
//
// Pre-baked DXBC shaders (`win_backdrop_warp_shaders_baked.h`, generated from
// `win_backdrop_warp_shaders.hlsl`) eliminate runtime D3DCompile.

#ifndef INVAR_WIN_BACKDROP_WARP_H
#define INVAR_WIN_BACKDROP_WARP_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <dcomp.h>
#include <roapi.h>
#include <hstring.h>
#include <inspectable.h>
#include <eventtoken.h>

#include <atomic>
#include <math.h>
#include <memory>
#include <new>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

#include "win_capture_owner.h"
#include "win_backdrop_warp_shaders_baked.h"

#ifndef LOAD_LIBRARY_SEARCH_SYSTEM32
#define LOAD_LIBRARY_SEARCH_SYSTEM32 0x00000800
#endif
#ifndef WS_EX_NOREDIRECTIONBITMAP
#define WS_EX_NOREDIRECTIONBITMAP 0x00200000L
#endif

namespace mb_win_bw {

template <class T>
struct ComPtr {
  T *p = nullptr;
  ComPtr() = default;
  ~ComPtr() { Reset(); }
  ComPtr(const ComPtr &o) : p(o.p) {
    if (p) p->AddRef();
  }
  ComPtr &operator=(const ComPtr &o) {
    if (this != std::addressof(o)) {
      if (o.p) o.p->AddRef();
      if (p) p->Release();
      p = o.p;
    }
    return *this;
  }
  ComPtr(ComPtr &&o) noexcept : p(o.p) { o.p = nullptr; }
  ComPtr &operator=(ComPtr &&o) noexcept {
    if (this != std::addressof(o)) {
      if (p) p->Release();
      p = o.p;
      o.p = nullptr;
    }
    return *this;
  }
  void Reset() {
    if (p) {
      p->Release();
      p = nullptr;
    }
  }
  void Attach(T *raw) {
    Reset();
    p = raw;
  }
  T *Get() const { return p; }
  T **GetAddressOf() { return &p; }
  T **operator&() {
    Reset();
    return &p;
  }
  T *operator->() const { return p; }
  explicit operator bool() const { return p != nullptr; }
};

struct EventHandle {
  HANDLE h = nullptr;
  EventHandle(bool manual_reset, bool initial_state)
      : h(CreateEventW(nullptr, manual_reset ? TRUE : FALSE, initial_state ? TRUE : FALSE, nullptr)) {}
  ~EventHandle() {
    if (h) CloseHandle(h);
  }
  EventHandle(const EventHandle &) = delete;
  EventHandle &operator=(const EventHandle &) = delete;
  bool valid() const { return h != nullptr; }
  void signal() const {
    if (h) SetEvent(h);
  }
};

struct BwSizeInt32 {
  int32_t Width;
  int32_t Height;
};

struct BwTimeSpan {
  int64_t Duration;
};

static const GUID BW_IID_IUnknown = {
    0x00000000, 0x0000, 0x0000, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
static const GUID BW_IID_IAgileObject = {
    0x94ea2b94, 0xe9cc, 0x49e0, {0xc0, 0xff, 0xee, 0x64, 0xca, 0x8f, 0x5b, 0x90}};
static const GUID BW_IID_IClosable = {
    0x30d5a829, 0x7fa4, 0x4026, {0x83, 0xbb, 0xd7, 0x5b, 0xae, 0x4e, 0xa9, 0x9e}};
static const GUID BW_IID_ID3D10Multithread = {
    0x9b7e4e00, 0x342c, 0x4106, {0xa1, 0x9f, 0x4f, 0x27, 0x04, 0xf6, 0x89, 0xf0}};
static const GUID BW_IID_IDXGIDevice = {
    0x54ec77fa, 0x1377, 0x44e6, {0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c}};
static const GUID BW_IID_IDXGIFactory2 = {
    0x50c83a1c, 0xe072, 0x4c48, {0x87, 0xb0, 0x36, 0x30, 0xfa, 0x36, 0xa6, 0xd0}};
static const GUID BW_IID_ID3D11Texture2D = {
    0x6f15aaf2, 0xd208, 0x4e89, {0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c}};
static const GUID BW_IID_IDCompositionDevice = {
    0xc37ea93a, 0xe7aa, 0x450d, {0xb1, 0x6f, 0x97, 0x46, 0xcb, 0x04, 0x07, 0xf3}};
static const GUID BW_IID_IDirect3DDevice = {
    0xa37624ab, 0x8d5f, 0x4650, {0x9d, 0x3e, 0x9e, 0xae, 0x3d, 0x9b, 0xc6, 0x70}};
static const GUID BW_IID_IGraphicsCaptureItemInterop = {
    0x3628e81b, 0x3cac, 0x4c60, {0xb7, 0xf4, 0x23, 0xce, 0x0e, 0x0c, 0x33, 0x56}};
static const GUID BW_IID_IGraphicsCaptureItem = {
    0x79c3f95b, 0x31f7, 0x4ec2, {0xa4, 0x64, 0x63, 0x2e, 0xf5, 0xd3, 0x07, 0x60}};
static const GUID BW_IID_IDirect3D11CaptureFramePoolStatics2 = {
    0x589b103f, 0x6bbc, 0x5df5, {0xa9, 0x91, 0x02, 0xe2, 0x8b, 0x3b, 0x66, 0xd5}};
static const GUID BW_IID_IGraphicsCaptureSessionStatics = {
    0x2224a540, 0x5974, 0x49aa, {0xb2, 0x32, 0x08, 0x82, 0x53, 0x6f, 0x4c, 0xb5}};
static const GUID BW_IID_IGraphicsCaptureSession2 = {
    0x2c39ae40, 0x7d2e, 0x5044, {0x80, 0x4e, 0x8b, 0x67, 0x99, 0xd4, 0xcf, 0x9e}};
static const GUID BW_IID_IGraphicsCaptureSession3 = {
    0xf2cdd966, 0x22ae, 0x5ea1, {0x95, 0x96, 0x3a, 0x28, 0x93, 0x44, 0xc3, 0xbe}};
static const GUID BW_IID_IDirect3DDxgiInterfaceAccess = {
    0xa9b3d012, 0x3df2, 0x4ee3, {0xb8, 0xd1, 0x86, 0x95, 0xf4, 0x57, 0xd3, 0xc1}};
static const GUID BW_IID_FrameArrivedHandler = {
    0x51a947f7, 0x79cf, 0x5a3e, {0xa3, 0xa5, 0x12, 0x89, 0xcf, 0xa6, 0xdf, 0xe8}};
static const GUID BW_IID_ItemClosedHandler = {
    0xe9c610c0, 0xa68c, 0x5bd9, {0x80, 0x21, 0x85, 0x89, 0x34, 0x6e, 0xee, 0xe2}};

struct IClosableLocal : public IInspectable {
  virtual HRESULT STDMETHODCALLTYPE Close() = 0;
};

struct IDirect3DDeviceLocal : public IInspectable {};
struct IDirect3DSurfaceLocal : public IInspectable {};

struct IGraphicsCaptureItemInteropLocal : public IUnknown {
  virtual HRESULT STDMETHODCALLTYPE CreateForWindow(HWND window, REFIID riid, void **result) = 0;
  virtual HRESULT STDMETHODCALLTYPE CreateForMonitor(HMONITOR monitor, REFIID riid, void **result) = 0;
};

struct IDirect3DDxgiInterfaceAccessLocal : public IUnknown {
  virtual HRESULT STDMETHODCALLTYPE GetInterface(REFIID iid, void **p) = 0;
};

template <class Sender>
struct ITypedEventHandlerLocal : public IUnknown {
  virtual HRESULT STDMETHODCALLTYPE Invoke(Sender *sender, IInspectable *args) = 0;
};

struct IGraphicsCaptureItemLocal : public IInspectable {
  virtual HRESULT STDMETHODCALLTYPE get_DisplayName(HSTRING *value) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_Size(BwSizeInt32 *value) = 0;
  virtual HRESULT STDMETHODCALLTYPE add_Closed(
      ITypedEventHandlerLocal<IGraphicsCaptureItemLocal> *handler,
      EventRegistrationToken *token) = 0;
  virtual HRESULT STDMETHODCALLTYPE remove_Closed(EventRegistrationToken token) = 0;
};

struct IDirect3D11CaptureFrameLocal : public IInspectable {
  virtual HRESULT STDMETHODCALLTYPE get_Surface(IDirect3DSurfaceLocal **value) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_SystemRelativeTime(BwTimeSpan *value) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_ContentSize(BwSizeInt32 *value) = 0;
};

struct IGraphicsCaptureSessionLocal : public IInspectable {
  virtual HRESULT STDMETHODCALLTYPE StartCapture() = 0;
};

struct IGraphicsCaptureSessionStaticsLocal : public IInspectable {
  virtual HRESULT STDMETHODCALLTYPE IsSupported(unsigned char *result) = 0;
};

struct IGraphicsCaptureSession2Local : public IInspectable {
  virtual HRESULT STDMETHODCALLTYPE get_IsCursorCaptureEnabled(unsigned char *value) = 0;
  virtual HRESULT STDMETHODCALLTYPE put_IsCursorCaptureEnabled(unsigned char value) = 0;
};

struct IGraphicsCaptureSession3Local : public IInspectable {
  virtual HRESULT STDMETHODCALLTYPE get_IsBorderRequired(unsigned char *value) = 0;
  virtual HRESULT STDMETHODCALLTYPE put_IsBorderRequired(unsigned char value) = 0;
};

struct IDirect3D11CaptureFramePoolLocal : public IInspectable {
  virtual HRESULT STDMETHODCALLTYPE Recreate(IDirect3DDeviceLocal *device, int32_t pixel_format,
                                             int32_t number_of_buffers, BwSizeInt32 size) = 0;
  virtual HRESULT STDMETHODCALLTYPE TryGetNextFrame(IDirect3D11CaptureFrameLocal **result) = 0;
  virtual HRESULT STDMETHODCALLTYPE add_FrameArrived(
      ITypedEventHandlerLocal<IDirect3D11CaptureFramePoolLocal> *handler,
      EventRegistrationToken *token) = 0;
  virtual HRESULT STDMETHODCALLTYPE remove_FrameArrived(EventRegistrationToken token) = 0;
  virtual HRESULT STDMETHODCALLTYPE CreateCaptureSession(IGraphicsCaptureItemLocal *item,
                                                         IGraphicsCaptureSessionLocal **result) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_DispatcherQueue(IInspectable **value) = 0;
};

struct IDirect3D11CaptureFramePoolStatics2Local : public IInspectable {
  virtual HRESULT STDMETHODCALLTYPE CreateFreeThreaded(
      IDirect3DDeviceLocal *device, int32_t pixel_format, int32_t number_of_buffers,
      BwSizeInt32 size, IDirect3D11CaptureFramePoolLocal **result) = 0;
};

// Holds shared ownership of EventHandle so an in-flight WinRT callback never signals a closed handle.
template <class Sender>
struct EventSignalHandler final : public ITypedEventHandlerLocal<Sender> {
  volatile LONG ref_ = 1;
  GUID iid_;
  std::shared_ptr<EventHandle> ev_;

  EventSignalHandler(const GUID &iid, std::shared_ptr<EventHandle> ev) : iid_(iid), ev_(std::move(ev)) {}

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
    if (!ppv) return E_POINTER;
    if (IsEqualGUID(riid, BW_IID_IUnknown) || IsEqualGUID(riid, iid_) ||
        IsEqualGUID(riid, BW_IID_IAgileObject)) {
      *ppv = static_cast<ITypedEventHandlerLocal<Sender> *>(this);
      AddRef();
      return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override {
    return static_cast<ULONG>(InterlockedIncrement(&ref_));
  }
  ULONG STDMETHODCALLTYPE Release() override {
    ULONG n = static_cast<ULONG>(InterlockedDecrement(&ref_));
    if (n == 0) delete this;
    return n;
  }
  HRESULT STDMETHODCALLTYPE Invoke(Sender *, IInspectable *) override {
    if (ev_) ev_->signal();
    return S_OK;
  }
};

enum {
  MAX_GRID = 256,
  MAX_FRAMES = 1024,
  MAX_TOTAL_VERTS = 1000000,
};

static constexpr double HIDE_EPS = 1.0 / 512.0;

struct DynApi {
  HMODULE d3d11 = nullptr;
  HMODULE dcomp = nullptr;
  HMODULE combase = nullptr;

  HRESULT(WINAPI *D3D11CreateDevice)(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT,
                                     const D3D_FEATURE_LEVEL *, UINT, UINT, ID3D11Device **,
                                     D3D_FEATURE_LEVEL *, ID3D11DeviceContext **) = nullptr;
  HRESULT(WINAPI *CreateDirect3D11DeviceFromDXGIDevice)(IDXGIDevice *, IInspectable **) = nullptr;
  HRESULT(WINAPI *DCompositionCreateDevice)(IDXGIDevice *, REFIID, void **) = nullptr;
  HRESULT(WINAPI *RoInitialize)(RO_INIT_TYPE) = nullptr;
  void(WINAPI *RoUninitialize)(void) = nullptr;
  HRESULT(WINAPI *RoGetActivationFactory)(HSTRING, REFIID, void **) = nullptr;
  HRESULT(WINAPI *WindowsCreateStringReference)(PCWSTR, UINT32, HSTRING_HEADER *, HSTRING *) = nullptr;

  bool combase_loaded = false;
  bool combase_ok = false;
  bool gpu_loaded = false;
  bool gpu_ok = false;
};

static DynApi g_dyn;
static SRWLOCK g_dyn_lock = SRWLOCK_INIT;

template <class Fn>
static void load_proc(HMODULE m, const char *name, Fn &dst) {
  FARPROC p = m ? GetProcAddress(m, name) : nullptr;
  if (p) memcpy(&dst, &p, sizeof(dst));
}

static bool ensure_combase_api() {
  AcquireSRWLockExclusive(&g_dyn_lock);
  if (!g_dyn.combase_loaded) {
    g_dyn.combase_loaded = true;
    g_dyn.combase = LoadLibraryExW(L"combase.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (g_dyn.combase) {
      load_proc(g_dyn.combase, "RoInitialize", g_dyn.RoInitialize);
      load_proc(g_dyn.combase, "RoUninitialize", g_dyn.RoUninitialize);
      load_proc(g_dyn.combase, "RoGetActivationFactory", g_dyn.RoGetActivationFactory);
      load_proc(g_dyn.combase, "WindowsCreateStringReference", g_dyn.WindowsCreateStringReference);
      g_dyn.combase_ok = g_dyn.RoInitialize && g_dyn.RoUninitialize && g_dyn.RoGetActivationFactory &&
                         g_dyn.WindowsCreateStringReference;
    }
  }
  bool r = g_dyn.combase_ok;
  ReleaseSRWLockExclusive(&g_dyn_lock);
  return r;
}

static bool ensure_dyn_api() {
  if (!ensure_combase_api()) return false;
  AcquireSRWLockExclusive(&g_dyn_lock);
  if (!g_dyn.gpu_loaded) {
    g_dyn.gpu_loaded = true;
    g_dyn.d3d11 = LoadLibraryExW(L"d3d11.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    g_dyn.dcomp = LoadLibraryExW(L"dcomp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (g_dyn.d3d11 && g_dyn.dcomp) {
      load_proc(g_dyn.d3d11, "D3D11CreateDevice", g_dyn.D3D11CreateDevice);
      load_proc(g_dyn.d3d11, "CreateDirect3D11DeviceFromDXGIDevice",
                g_dyn.CreateDirect3D11DeviceFromDXGIDevice);
      load_proc(g_dyn.dcomp, "DCompositionCreateDevice", g_dyn.DCompositionCreateDevice);
      g_dyn.gpu_ok = g_dyn.D3D11CreateDevice && g_dyn.CreateDirect3D11DeviceFromDXGIDevice &&
                     g_dyn.DCompositionCreateDevice;
    }
  }
  bool r = g_dyn.combase_ok && g_dyn.gpu_ok;
  ReleaseSRWLockExclusive(&g_dyn_lock);
  return r;
}

// RAII WinRT apartment guard: declare FIRST so every COM/WinRT wrapper releases before RoUninitialize.
struct RoApartmentGuard {
  bool should_uninit = false;
  bool ok = false;

  explicit RoApartmentGuard(bool allow_changed_mode) {
    if (!g_dyn.RoInitialize || !g_dyn.RoUninitialize) return;
    HRESULT hr = g_dyn.RoInitialize(RO_INIT_MULTITHREADED);
    if (SUCCEEDED(hr)) {
      should_uninit = true;
      ok = true;
    } else if (allow_changed_mode && hr == RPC_E_CHANGED_MODE) {
      ok = true;
    }
  }
  ~RoApartmentGuard() {
    if (should_uninit && g_dyn.RoUninitialize) g_dyn.RoUninitialize();
  }
  RoApartmentGuard(const RoApartmentGuard &) = delete;
  RoApartmentGuard &operator=(const RoApartmentGuard &) = delete;
};

static uint32_t win_build_number() {
  typedef LONG(WINAPI * RtlGetVersionFn)(OSVERSIONINFOEXW *);
  HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
  if (!ntdll) return 0;
  RtlGetVersionFn fn = nullptr;
  FARPROC p = GetProcAddress(ntdll, "RtlGetVersion");
  if (!p) return 0;
  memcpy(&fn, &p, sizeof(fn));
  OSVERSIONINFOEXW osvi = {};
  osvi.dwOSVersionInfoSize = sizeof(osvi);
  if (fn(&osvi) != 0) return 0;
  return osvi.dwMajorVersion >= 10 ? osvi.dwBuildNumber : 0;
}

static bool system32_dll_exists(const wchar_t *dll) {
  wchar_t sysdir[MAX_PATH] = {};
  UINT n = GetSystemDirectoryW(sysdir, MAX_PATH);
  if (n == 0 || n >= MAX_PATH - 32) return false;
  wchar_t path[MAX_PATH] = {};
  wcscpy_s(path, sysdir);
  wcscat_s(path, L"\\");
  wcscat_s(path, dll);
  return GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}

#ifdef INVAR_WIN_BW_TESTING
enum TestFailureKind {
  TEST_FAIL_NONE = 0,
  TEST_FAIL_TRY_GET_NEXT_FRAME = 1,
  TEST_FAIL_SIZE_CHANGE = 2,
  TEST_FAIL_PRESENT = 3,
};
struct TestHooks {
  bool mock_worker = false;
  bool force_supported = false;
  bool fail_owner_excl = false;
  bool fail_affinity_query = false;
  bool fail_worker_init = false;
  bool mock_empty_frames_forever = false;
  std::atomic<int> inject_failure{TEST_FAIL_NONE};
  std::atomic<int> first_frame_empty_polls{0};  // >0: drop N real polls; <0: never yield a frame
  DWORD first_frame_timeout_ms = 1500;
  DWORD mock_first_frame_delay_ms = 0;
  DWORD init_wait_ms = 2500;
  DWORD close_wait_ms = 5000;
  DWORD worker_exit_delay_ms = 0;
  std::shared_ptr<EventHandle> mock_closed_ev;
  std::shared_ptr<EventHandle> mock_worker_exited_ev;
  std::atomic<int> live_slots{0};
};
static TestHooks g_test;
#endif

static SRWLOCK g_probe_lock = SRWLOCK_INIT;
static int g_wgc_probe_cached = -1;  // -1 unknown, 0 unsupported, 1 supported

static bool probe_wgc_is_supported_once() {
  AcquireSRWLockShared(&g_probe_lock);
  int cached = g_wgc_probe_cached;
  ReleaseSRWLockShared(&g_probe_lock);
  if (cached >= 0) return cached > 0;

  bool supported = false;
  bool decisive = false;
  if (system32_dll_exists(L"d3d11.dll") && system32_dll_exists(L"dcomp.dll") &&
      system32_dll_exists(L"combase.dll") && ensure_combase_api()) {
    RoApartmentGuard ro(true);
    if (ro.ok) {
      ComPtr<IGraphicsCaptureSessionStaticsLocal> statics;
      const wchar_t *cls = L"Windows.Graphics.Capture.GraphicsCaptureSession";
      HSTRING_HEADER hh = {};
      HSTRING hs = nullptr;
      if (SUCCEEDED(g_dyn.WindowsCreateStringReference(cls, static_cast<UINT32>(wcslen(cls)), &hh, &hs)) &&
          SUCCEEDED(g_dyn.RoGetActivationFactory(hs, BW_IID_IGraphicsCaptureSessionStatics,
                                                 reinterpret_cast<void **>(statics.GetAddressOf()))) &&
          statics) {
        unsigned char is_sup = 0;
        if (SUCCEEDED(statics->IsSupported(&is_sup))) {
          decisive = true;
          supported = (is_sup != 0);
        }
      }
    }
  }
  if (decisive) {
    AcquireSRWLockExclusive(&g_probe_lock);
    g_wgc_probe_cached = supported ? 1 : 0;
    ReleaseSRWLockExclusive(&g_probe_lock);
  }
  return supported;
}

static bool probe_supported() {
#ifdef INVAR_WIN_BW_TESTING
  if (g_test.force_supported) return true;
#endif
  // Require build 20348+ (Windows 11 / Server 2022) where IGraphicsCaptureSession3::put_IsBorderRequired
  // was introduced. Calling put_IsBorderRequired(0) requests borderless capture (subject to OS
  // authorization/policy: Windows may still render a capture border if unauthorized for the session).
  if (win_build_number() < 20348u) return false;
  // Never permanently cache SM_REMOTESESSION: remote sessions can attach/detach dynamically.
  if (GetSystemMetrics(SM_REMOTESESSION) != 0) return false;
  return probe_wgc_is_supported_once();
}

// Per-owner WDA_EXCLUDEFROMCAPTURE refcounting aligned with win_capture_owner.h.
struct OwnerExclusionEntry {
  HWND hwnd = nullptr;
  DWORD tid = 0;
  DWORD prev_affinity = WDA_NONE;
  int refcount = 0;
};

static SRWLOCK g_owner_excl_lock = SRWLOCK_INIT;
static std::vector<OwnerExclusionEntry> g_owner_excls;

static bool acquire_owner_exclusion(HWND hwnd, DWORD tid) {
  if (!mb_win_capture_owner_still_valid(hwnd, tid)) return false;
  AcquireSRWLockExclusive(&g_owner_excl_lock);
#ifdef INVAR_WIN_BW_TESTING
  if (g_test.fail_owner_excl) {
    ReleaseSRWLockExclusive(&g_owner_excl_lock);
    return false;
  }
#endif
  for (size_t i = 0; i < g_owner_excls.size(); ++i) {
    if (g_owner_excls[i].hwnd == hwnd) {
      if (g_owner_excls[i].tid == tid) {
        DWORD cur = WDA_NONE;
        BOOL qok = GetWindowDisplayAffinity(hwnd, &cur);
        if (!qok || cur != WDA_EXCLUDEFROMCAPTURE) {
          if (!SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE)) {
            ReleaseSRWLockExclusive(&g_owner_excl_lock);
            return false;
          }
          // Preserve an external mid-stream affinity change (e.g. WDA_MONITOR) so closing
          // the last warp restores the caller's updated affinity instead of the stale initial one.
          if (qok && cur != WDA_EXCLUDEFROMCAPTURE) {
            g_owner_excls[i].prev_affinity = cur;
          }
        }
        g_owner_excls[i].refcount++;
        ReleaseSRWLockExclusive(&g_owner_excl_lock);
        return true;
      }
      g_owner_excls.erase(g_owner_excls.begin() + static_cast<ptrdiff_t>(i));
      break;
    }
  }
  DWORD prev = WDA_NONE;
  int qok = GetWindowDisplayAffinity(hwnd, &prev) ? 1 : 0;
  if (!qok) prev = WDA_NONE;
  if (prev != WDA_EXCLUDEFROMCAPTURE) {
    if (!SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE)) {
      ReleaseSRWLockExclusive(&g_owner_excl_lock);
      return false;
    }
  }
  OwnerExclusionEntry e;
  e.hwnd = hwnd;
  e.tid = tid;
  e.prev_affinity = prev;
  e.refcount = 1;
  g_owner_excls.push_back(e);
  ReleaseSRWLockExclusive(&g_owner_excl_lock);
  return true;
}

static void release_owner_exclusion(HWND hwnd, DWORD tid) {
  if (!hwnd || !tid) return;
  AcquireSRWLockExclusive(&g_owner_excl_lock);
  for (size_t i = 0; i < g_owner_excls.size(); ++i) {
    if (g_owner_excls[i].hwnd == hwnd && g_owner_excls[i].tid == tid) {
      g_owner_excls[i].refcount--;
      if (g_owner_excls[i].refcount > 0) {
        ReleaseSRWLockExclusive(&g_owner_excl_lock);
        return;
      }
      DWORD prev = g_owner_excls[i].prev_affinity;
      g_owner_excls.erase(g_owner_excls.begin() + static_cast<ptrdiff_t>(i));
      if (mb_win_capture_owner_still_valid(hwnd, tid)) {
        DWORD cur = WDA_NONE;
        int qok = GetWindowDisplayAffinity(hwnd, &cur) ? 1 : 0;
#ifdef INVAR_WIN_BW_TESTING
        if (g_test.fail_affinity_query) {
          qok = 0;
          cur = WDA_NONE;
        }
#endif
        if (mb_win_capture_should_restore_affinity(qok, cur, prev)) {
          SetWindowDisplayAffinity(hwnd, prev);
        }
      }
      ReleaseSRWLockExclusive(&g_owner_excl_lock);
      return;
    }
  }
  ReleaseSRWLockExclusive(&g_owner_excl_lock);
}

#ifdef INVAR_WIN_BW_TESTING
static int test_owner_excl_refcount(HWND hwnd) {
  AcquireSRWLockShared(&g_owner_excl_lock);
  int rc = 0;
  for (const auto &e : g_owner_excls) {
    if (e.hwnd == hwnd) {
      rc = e.refcount;
      break;
    }
  }
  ReleaseSRWLockShared(&g_owner_excl_lock);
  return rc;
}
#endif

struct OwnerExclusionGuard {
  HWND hwnd = nullptr;
  DWORD tid = 0;
  std::atomic<bool> held{false};

  bool acquire(HWND h, DWORD t) {
    if (!h || !t) return true;
    if (!acquire_owner_exclusion(h, t)) return false;
    hwnd = h;
    tid = t;
    held.store(true, std::memory_order_release);
    return true;
  }
  void release() {
    if (held.exchange(false, std::memory_order_acq_rel)) {
      release_owner_exclusion(hwnd, tid);
    }
  }
  ~OwnerExclusionGuard() { release(); }
};

static double monitor_sdr_gain(HMONITOR monitor) {
  MONITORINFOEXW info = {};
  info.cbSize = sizeof(info);
  UINT32 np = 0, nm = 0;
  if (!GetMonitorInfoW(monitor, &info) ||
      GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm) != ERROR_SUCCESS)
    return 1.0;
  std::vector<DISPLAYCONFIG_PATH_INFO> paths(np);
  std::vector<DISPLAYCONFIG_MODE_INFO> modes(nm);
  if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths.data(), &nm, modes.data(), nullptr) != ERROR_SUCCESS)
    return 1.0;
  for (UINT32 i = 0; i < np; ++i) {
    DISPLAYCONFIG_SOURCE_DEVICE_NAME name = {};
    name.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(name),
                   paths[i].sourceInfo.adapterId, paths[i].sourceInfo.id};
    if (DisplayConfigGetDeviceInfo(&name.header) != ERROR_SUCCESS ||
        _wcsicmp(info.szDevice, name.viewGdiDeviceName) != 0)
      continue;
    DISPLAYCONFIG_SDR_WHITE_LEVEL white = {};
    white.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL, sizeof(white),
                    paths[i].targetInfo.adapterId, paths[i].targetInfo.id};
    if (DisplayConfigGetDeviceInfo(&white.header) == ERROR_SUCCESS && white.SDRWhiteLevel > 0)
      return 1000.0 / static_cast<double>(white.SDRWhiteLevel);
  }
  return 1.0;
}

struct FrameState {
  std::vector<float> uvs;
  double blur = 0.0;
  double dim = 0.0;
  double opacity = 0.0;
  double rgb[6] = {0, 0, 0, 0, 0, 0};
  bool has_rgb = false;
};

struct Slot {
  int32_t handle = 0;
  int32_t wid = 0;
  int32_t below_wid = -1;
  int32_t cols = 0;
  int32_t rows = 0;
  double sample_scale = 0.5;
  HWND anchor_hwnd = nullptr;
  DWORD anchor_tid = 0;
  HWND below_hwnd = nullptr;
  DWORD below_tid = 0;
  bool want_topmost = true;
  OwnerExclusionGuard below_excl;
  HMONITOR monitor = nullptr;
  RECT mon_rect = {};
  double dpi_scale = 1.0;
  LARGE_INTEGER qpf = {};

  SRWLOCK lock = SRWLOCK_INIT;
  std::shared_ptr<EventHandle> stop_ev;
  std::shared_ptr<EventHandle> wake_ev;
  std::shared_ptr<EventHandle> ready_ev;
  HANDLE thread = nullptr;
  std::atomic<bool> init_ok{false};
  std::atomic<bool> dead{false};
  std::atomic<uint64_t> present_count{0};

  bool has_rect = false;
  double rx = 0, ry = 0, rw = 0, rh = 0;

  bool has_static_frame = false;
  FrameState static_frame;

  bool playing = false;
  bool play_started = false;
  LONGLONG play_start_qpc = 0;
  double play_duration_ms = 0.0;
  std::vector<FrameState> play_frames;

  Slot() {
#ifdef INVAR_WIN_BW_TESTING
    g_test.live_slots.fetch_add(1, std::memory_order_relaxed);
#endif
  }
  ~Slot() {
    if (thread) {
      CloseHandle(thread);
      thread = nullptr;
    }
    below_excl.release();
#ifdef INVAR_WIN_BW_TESTING
    g_test.live_slots.fetch_sub(1, std::memory_order_relaxed);
#endif
  }
};

static SRWLOCK g_slots_lock = SRWLOCK_INIT;
static std::vector<std::shared_ptr<Slot>> g_slots;
static int32_t g_next_handle = 1;

static std::shared_ptr<Slot> find_slot_copy(int32_t handle) {
  AcquireSRWLockShared(&g_slots_lock);
  std::shared_ptr<Slot> out;
  for (const auto &s : g_slots) {
    if (s && s->handle == handle) {
      out = s;
      break;
    }
  }
  ReleaseSRWLockShared(&g_slots_lock);
  return out;
}

static void unlink_slot_if_present(int32_t handle) {
  if (handle <= 0) return;
  AcquireSRWLockExclusive(&g_slots_lock);
  for (size_t i = 0; i < g_slots.size(); ++i) {
    if (g_slots[i] && g_slots[i]->handle == handle) {
      g_slots.erase(g_slots.begin() + static_cast<ptrdiff_t>(i));
      break;
    }
  }
  ReleaseSRWLockExclusive(&g_slots_lock);
}

static void stop_slots_parallel(const std::vector<std::shared_ptr<Slot>> &victims,
                                DWORD max_wait_override = INFINITE) {
  std::vector<HANDLE> threads;
  threads.reserve(victims.size());
  for (const auto &s : victims) {
    if (!s) continue;
    s->dead.store(true, std::memory_order_release);
    if (s->stop_ev) s->stop_ev->signal();
    if (s->wake_ev) s->wake_ev->signal();

    HANDLE th = nullptr;
    AcquireSRWLockExclusive(&s->lock);
    th = s->thread;
    s->thread = nullptr;
    ReleaseSRWLockExclusive(&s->lock);
    if (th) threads.push_back(th);
  }
  if (threads.empty()) return;

  DWORD wait_ms = 5000;
#ifdef INVAR_WIN_BW_TESTING
  wait_ms = g_test.close_wait_ms;
#endif
  if (max_wait_override != INFINITE && max_wait_override < wait_ms) {
    wait_ms = max_wait_override;
  }

  // Wait concurrently across all victim threads within one shared bounded budget.
  ULONGLONG deadline = GetTickCount64() + wait_ms;
  size_t off = 0;
  while (off < threads.size()) {
    DWORD batch = static_cast<DWORD>(threads.size() - off);
    if (batch > MAXIMUM_WAIT_OBJECTS) batch = MAXIMUM_WAIT_OBJECTS;
    ULONGLONG now = GetTickCount64();
    DWORD rem = (now < deadline) ? static_cast<DWORD>(deadline - now) : 0;
    WaitForMultipleObjects(batch, threads.data() + off, TRUE, rem);
    off += batch;
  }
  // Closing thread handles never frees Slot/events/owner exclusion prematurely: any worker
  // still running retains its shared_ptr<Slot> and releases resources on exit.
  for (HANDLE th : threads) CloseHandle(th);
}

static void stop_and_wait_slot(const std::shared_ptr<Slot> &s, DWORD max_wait_override = INFINITE) {
  if (!s) return;
  std::vector<std::shared_ptr<Slot>> one(1, s);
  stop_slots_parallel(one, max_wait_override);
}

static bool valid_grid(int32_t cols, int32_t rows) {
  return cols >= 1 && cols <= MAX_GRID && rows >= 1 && rows <= MAX_GRID;
}

static double clamp_d(double x, double lo, double hi) {
  if (!(x == x)) return lo;
  return x < lo ? lo : (x > hi ? hi : x);
}

static float sanitize_f(float x) {
  return isfinite(x) ? x : 0.0f;
}

struct WarpVertex {
  float px, py;
  float u, v;
};

struct BlurCB {
  float step[4];
  float w0[4];
  float off[4];
  float w4[4];
};

struct WarpCB {
  float params[4];
  float rgb_rg[4];
  float rgb_b[4];
};

static void compute_gaussian_9tap(float sigma, BlurCB *out, float dx, float dy) {
  memset(out, 0, sizeof(*out));
  out->step[0] = dx;
  out->step[1] = dy;
  if (sigma < 0.2f) {
    out->w0[0] = 1.0f;
    return;
  }
  float w_raw[9];
  float sum = 1.0f;
  w_raw[0] = 1.0f;
  float inv2s2 = 1.0f / (2.0f * sigma * sigma);
  for (int i = 1; i <= 8; ++i) {
    w_raw[i] = expf(-(float)(i * i) * inv2s2);
    sum += 2.0f * w_raw[i];
  }
  for (int i = 0; i <= 8; ++i) w_raw[i] /= sum;
  out->w0[0] = w_raw[0];
  float pair_w[4], pair_o[4];
  for (int p = 0; p < 4; ++p) {
    int i0 = 1 + p * 2;
    int i1 = i0 + 1;
    float w = w_raw[i0] + w_raw[i1];
    pair_w[p] = w;
    pair_o[p] = w > 1e-6f ? (w_raw[i0] * (float)i0 + w_raw[i1] * (float)i1) / w : (float)i0;
  }
  out->w0[1] = pair_w[0];
  out->w0[2] = pair_w[1];
  out->w0[3] = pair_w[2];
  out->w4[0] = pair_w[3];
  out->off[0] = pair_o[0];
  out->off[1] = pair_o[1];
  out->off[2] = pair_o[2];
  out->off[3] = pair_o[3];
}

struct RtTex {
  ComPtr<ID3D11Texture2D> tex;
  ComPtr<ID3D11RenderTargetView> rtv;
  ComPtr<ID3D11ShaderResourceView> srv;
  int w = 0, h = 0;
};

static bool create_rt_tex(ID3D11Device *dev, int w, int h, RtTex &out) {
  out = {};
  D3D11_TEXTURE2D_DESC td = {};
  td.Width = static_cast<UINT>(w);
  td.Height = static_cast<UINT>(h);
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  if (FAILED(dev->CreateTexture2D(&td, nullptr, &out.tex))) return false;
  if (FAILED(dev->CreateRenderTargetView(out.tex.Get(), nullptr, &out.rtv))) return false;
  if (FAILED(dev->CreateShaderResourceView(out.tex.Get(), nullptr, &out.srv))) return false;
  out.w = w;
  out.h = h;
  return true;
}

static LRESULT CALLBACK bw_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == WM_NCHITTEST) return HTTRANSPARENT;
  if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
  return DefWindowProcW(hwnd, msg, wp, lp);
}

static bool ensure_wnd_class() {
  static volatile LONG registered = 0;
  if (InterlockedCompareExchange(&registered, 1, 0) == 0) {
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = bw_wnd_proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"InvarWinBackdropWarpWnd";
    RegisterClassExW(&wc);
  }
  return true;
}

template <class T>
static void close_winrt(ComPtr<T> &obj) {
  ComPtr<IClosableLocal> c;
  if (obj && SUCCEEDED(obj->QueryInterface(BW_IID_IClosable,
                                           reinterpret_cast<void **>(c.GetAddressOf())))) {
    c->Close();
  }
  obj.Reset();
}

struct WgcState {
  ComPtr<IGraphicsCaptureItemLocal> item;
  ComPtr<IDirect3D11CaptureFramePoolLocal> pool;
  ComPtr<IGraphicsCaptureSessionLocal> session;
  EventRegistrationToken arrived_tok = {};
  EventRegistrationToken closed_tok = {};
  bool has_arrived = false;
  bool has_closed = false;
  std::shared_ptr<EventHandle> arrived_ev;
  std::shared_ptr<EventHandle> closed_ev;

  ~WgcState() {
    if (has_arrived && pool) pool->remove_FrameArrived(arrived_tok);
    if (has_closed && item) item->remove_Closed(closed_tok);
    close_winrt(session);
    close_winrt(pool);
    item.Reset();
  }
};

static void sample_interpolated(const std::vector<FrameState> &frames, double t, FrameState &out) {
  size_t n = frames.size();
  if (n == 0) return;
  if (n == 1 || t <= 0.0) {
    out = frames[0];
    return;
  }
  if (t >= 1.0) {
    out = frames[n - 1];
    return;
  }
  double scaled = t * static_cast<double>(n - 1);
  size_t i0 = static_cast<size_t>(scaled);
  if (i0 >= n - 1) i0 = n - 2;
  double f = clamp_d(scaled - static_cast<double>(i0), 0.0, 1.0);
  const FrameState &a = frames[i0];
  const FrameState &b = frames[i0 + 1];
  out.uvs.resize(a.uvs.size());
  float ff = static_cast<float>(f);
  float fa = 1.0f - ff;
  for (size_t k = 0; k < a.uvs.size(); ++k) {
    out.uvs[k] = a.uvs[k] * fa + b.uvs[k] * ff;
  }
  out.blur = a.blur + (b.blur - a.blur) * f;
  out.dim = a.dim + (b.dim - a.dim) * f;
  out.opacity = a.opacity + (b.opacity - a.opacity) * f;
  out.has_rgb = a.has_rgb || b.has_rgb;
  for (int k = 0; k < 6; ++k) out.rgb[k] = a.rgb[k] + (b.rgb[k] - a.rgb[k]) * f;
}

struct HwndGuard {
  HWND hwnd = nullptr;
  ~HwndGuard() {
    if (hwnd) DestroyWindow(hwnd);
  }
  HwndGuard() = default;
  HwndGuard(const HwndGuard &) = delete;
  HwndGuard &operator=(const HwndGuard &) = delete;
};

static void invalidate_slot_on_failure(const std::shared_ptr<Slot> &slot, HWND hwnd) {
  if (hwnd) ShowWindow(hwnd, SW_HIDE);
  slot->dead.store(true, std::memory_order_release);
  unlink_slot_if_present(slot->handle);
}

#ifdef INVAR_WIN_BW_TESTING
static void run_mock_worker(const std::shared_ptr<Slot> &slot) {
  if (g_test.fail_worker_init) {
    invalidate_slot_on_failure(slot, nullptr);
    slot->ready_ev->signal();
    return;
  }
  std::shared_ptr<EventHandle> closed_ev = g_test.mock_closed_ev;

  // Mirror run_real_worker: do not signal init_ok until the first valid frame arrives,
  // and fail closed if the first-frame timeout elapses on persistent empty frames.
  if (g_test.mock_empty_frames_forever || g_test.mock_first_frame_delay_ms > 0) {
    ULONGLONG start_ms = GetTickCount64();
    ULONGLONG deadline_ms = start_ms + g_test.first_frame_timeout_ms;
    bool got_first = false;
    while (WaitForSingleObject(slot->stop_ev->h, 0) == WAIT_TIMEOUT) {
      if (closed_ev && WaitForSingleObject(closed_ev->h, 0) == WAIT_OBJECT_0) break;
      if (!mb_win_capture_owner_still_valid(slot->anchor_hwnd, slot->anchor_tid) ||
          (slot->below_hwnd && !mb_win_capture_owner_still_valid(slot->below_hwnd, slot->below_tid))) {
        break;
      }
      ULONGLONG now = GetTickCount64();
      if (!g_test.mock_empty_frames_forever && now - start_ms >= g_test.mock_first_frame_delay_ms) {
        got_first = true;
        break;
      }
      if (now >= deadline_ms) break;
      DWORD rem = static_cast<DWORD>(deadline_ms - now);
      if (rem > 8) rem = 8;
      HANDLE waits[2];
      DWORD n = 0;
      waits[n++] = slot->stop_ev->h;
      if (closed_ev && closed_ev->valid()) waits[n++] = closed_ev->h;
      WaitForMultipleObjects(n, waits, FALSE, rem);
    }
    if (!got_first) {
      invalidate_slot_on_failure(slot, nullptr);
      slot->ready_ev->signal();
      return;
    }
  }

  slot->init_ok.store(true, std::memory_order_release);
  slot->ready_ev->signal();

  bool fatal_error = false;
  while (WaitForSingleObject(slot->stop_ev->h, 0) == WAIT_TIMEOUT) {
    if (closed_ev && WaitForSingleObject(closed_ev->h, 0) == WAIT_OBJECT_0) {
      fatal_error = true;
      break;
    }
    if (!mb_win_capture_owner_still_valid(slot->anchor_hwnd, slot->anchor_tid) ||
        (slot->below_hwnd && !mb_win_capture_owner_still_valid(slot->below_hwnd, slot->below_tid))) {
      fatal_error = true;
      break;
    }
    int inj = g_test.inject_failure.exchange(TEST_FAIL_NONE, std::memory_order_acq_rel);
    if (inj != TEST_FAIL_NONE) {
      fatal_error = true;
      break;
    }
    AcquireSRWLockExclusive(&slot->lock);
    if (slot->playing && !slot->play_frames.empty()) {
      LARGE_INTEGER now_qpc = {};
      QueryPerformanceCounter(&now_qpc);
      if (!slot->play_started) {
        slot->play_started = true;
        slot->play_start_qpc = now_qpc.QuadPart;
      }
      double elapsed_ms = (slot->qpf.QuadPart > 0)
                              ? static_cast<double>(now_qpc.QuadPart - slot->play_start_qpc) * 1000.0 /
                                    static_cast<double>(slot->qpf.QuadPart)
                              : slot->play_duration_ms;
      double t = slot->play_duration_ms > 0.0 ? clamp_d(elapsed_ms / slot->play_duration_ms, 0.0, 1.0) : 1.0;
      if (t >= 1.0) {
        FrameState end_f;
        sample_interpolated(slot->play_frames, 1.0, end_f);
        slot->static_frame = std::move(end_f);
        slot->has_static_frame = true;
        slot->playing = false;
        slot->play_started = false;
        slot->play_frames.clear();
      }
    }
    ReleaseSRWLockExclusive(&slot->lock);

    HANDLE waits[3];
    DWORD n = 0;
    waits[n++] = slot->stop_ev->h;
    waits[n++] = slot->wake_ev->h;
    if (closed_ev && closed_ev->valid()) waits[n++] = closed_ev->h;
    WaitForMultipleObjects(n, waits, FALSE, 5);
  }
  if (fatal_error) {
    invalidate_slot_on_failure(slot, nullptr);
  }
  if (g_test.worker_exit_delay_ms > 0) {
    Sleep(g_test.worker_exit_delay_ms);
  }
}
#endif

static void run_real_worker(const std::shared_ptr<Slot> &slot) {
  if (!ensure_dyn_api()) return;

  // Declare RoApartmentGuard FIRST so every COM/WinRT object below releases strictly before RoUninitialize.
  RoApartmentGuard ro_guard(false);
  if (!ro_guard.ok) return;

  int mon_w = slot->mon_rect.right - slot->mon_rect.left;
  int mon_h = slot->mon_rect.bottom - slot->mon_rect.top;
  if (mon_w <= 0 || mon_h <= 0) return;

  int sc_w = static_cast<int>(round(static_cast<double>(mon_w) * slot->sample_scale));
  int sc_h = static_cast<int>(round(static_cast<double>(mon_h) * slot->sample_scale));
  if (sc_w < 64) sc_w = 64;
  if (sc_h < 64) sc_h = 64;
  if (sc_w > mon_w) sc_w = mon_w;
  if (sc_h > mon_h) sc_h = mon_h;

  // 1. Create dedicated D3D11 device + DirectComposition visual.
  ComPtr<ID3D11Device> dev;
  ComPtr<ID3D11DeviceContext> ctx;
  D3D_FEATURE_LEVEL fls[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
                             D3D_FEATURE_LEVEL_10_0};
  HRESULT hr = g_dyn.D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                       D3D11_CREATE_DEVICE_BGRA_SUPPORT, fls, 4, D3D11_SDK_VERSION,
                                       &dev, nullptr, &ctx);
  if (FAILED(hr) || !dev || !ctx) return;

  ComPtr<ID3D10Multithread> mt;
  if (SUCCEEDED(dev->QueryInterface(BW_IID_ID3D10Multithread,
                                    reinterpret_cast<void **>(mt.GetAddressOf())))) {
    mt->SetMultithreadProtected(TRUE);
  }

  ComPtr<IDXGIDevice> dxgi_dev;
  ComPtr<IDXGIAdapter> adapter;
  ComPtr<IDXGIFactory2> factory;
  if (FAILED(dev->QueryInterface(BW_IID_IDXGIDevice,
                                 reinterpret_cast<void **>(dxgi_dev.GetAddressOf()))) ||
      FAILED(dxgi_dev->GetAdapter(&adapter)) ||
      FAILED(adapter->GetParent(BW_IID_IDXGIFactory2,
                                reinterpret_cast<void **>(factory.GetAddressOf())))) {
    return;
  }

  ComPtr<IDCompositionDevice> dcomp;
  if (FAILED(g_dyn.DCompositionCreateDevice(dxgi_dev.Get(), BW_IID_IDCompositionDevice,
                                            reinterpret_cast<void **>(dcomp.GetAddressOf())))) {
    return;
  }

  // 2. Create click-through DComp overlay HWND with capture exclusion applied BEFORE layered bit.
  ensure_wnd_class();
  DWORD base_ex = WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
  if (slot->want_topmost) base_ex |= WS_EX_TOPMOST;
  HwndGuard hwnd_guard;
  hwnd_guard.hwnd = CreateWindowExW(base_ex, L"InvarWinBackdropWarpWnd", L"", WS_POPUP,
                                    slot->mon_rect.left, slot->mon_rect.top, mon_w, mon_h, nullptr, nullptr,
                                    GetModuleHandleW(nullptr), nullptr);
  if (!hwnd_guard.hwnd) return;
  HWND hwnd = hwnd_guard.hwnd;

  if (!SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE)) return;
  SetWindowLongPtrW(hwnd, GWL_EXSTYLE, base_ex | WS_EX_LAYERED | WS_EX_TRANSPARENT);
  SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
               SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
  DWORD check_aff = WDA_NONE;
  if (!GetWindowDisplayAffinity(hwnd, &check_aff) || check_aff != WDA_EXCLUDEFROMCAPTURE) return;

  // 3. Create composition swap chain sized to `sample_scale` + DComp hardware upscale transform.
  DXGI_SWAP_CHAIN_DESC1 scd = {};
  scd.Width = static_cast<UINT>(sc_w);
  scd.Height = static_cast<UINT>(sc_h);
  scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  scd.SampleDesc.Count = 1;
  scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  scd.BufferCount = 2;
  scd.Scaling = DXGI_SCALING_STRETCH;
  scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
  scd.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
  ComPtr<IDXGISwapChain1> swap;
  if (FAILED(factory->CreateSwapChainForComposition(dev.Get(), &scd, nullptr, &swap))) return;

  ComPtr<IDCompositionTarget> target;
  ComPtr<IDCompositionVisual> visual;
  if (FAILED(dcomp->CreateTargetForHwnd(hwnd, TRUE, &target)) || FAILED(dcomp->CreateVisual(&visual))) {
    return;
  }
  if (FAILED(visual->SetContent(swap.Get()))) return;
  if (sc_w != mon_w || sc_h != mon_h) {
    D2D_MATRIX_3X2_F mat = {};
    mat._11 = static_cast<float>(mon_w) / static_cast<float>(sc_w);
    mat._22 = static_cast<float>(mon_h) / static_cast<float>(sc_h);
    if (FAILED(visual->SetTransform(mat))) return;
  }
  if (FAILED(target->SetRoot(visual.Get()))) return;

  // Clear swap chain to fully transparent before showing the window.
  {
    ComPtr<ID3D11Texture2D> bb;
    ComPtr<ID3D11RenderTargetView> bb_rtv;
    if (FAILED(swap->GetBuffer(0, BW_IID_ID3D11Texture2D, reinterpret_cast<void **>(bb.GetAddressOf()))) ||
        FAILED(dev->CreateRenderTargetView(bb.Get(), nullptr, &bb_rtv))) {
      return;
    }
    const float zero[4] = {0, 0, 0, 0};
    ctx->ClearRenderTargetView(bb_rtv.Get(), zero);
    if (FAILED(swap->Present(0, 0))) return;
  }
  if (FAILED(dcomp->Commit())) return;

  // 4. Create pre-baked DXBC shaders & GPU resources (0 runtime D3DCompile).
  ComPtr<ID3D11VertexShader> fs_vs, warp_vs;
  ComPtr<ID3D11PixelShader> copy_ps, blur_ps, warp_ps;
  ComPtr<ID3D11InputLayout> warp_layout;
  ComPtr<ID3D11SamplerState> lin_samp;
  ComPtr<ID3D11RasterizerState> rs_none;
  ComPtr<ID3D11BlendState> bs_replace;
  ComPtr<ID3D11Buffer> copy_cb, blur_cb, warp_cb, warp_vb, warp_ib;

  D3D11_INPUT_ELEMENT_DESC ied[2] = {
      {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
      {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
  };
  D3D11_SAMPLER_DESC sd = {};
  sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
  sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  D3D11_RASTERIZER_DESC rsd = {};
  rsd.FillMode = D3D11_FILL_SOLID;
  rsd.CullMode = D3D11_CULL_NONE;
  rsd.DepthClipEnable = TRUE;
  D3D11_BLEND_DESC bsd = {};
  bsd.RenderTarget[0].BlendEnable = FALSE;
  bsd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;

  auto make_cb = [&](UINT bytes, ComPtr<ID3D11Buffer> &out) {
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = bytes;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    return SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &out));
  };

  size_t n_verts = static_cast<size_t>(slot->cols + 1) * static_cast<size_t>(slot->rows + 1);
  size_t n_indices = static_cast<size_t>(slot->cols) * static_cast<size_t>(slot->rows) * 6;
  std::vector<uint32_t> indices(n_indices);
  {
    uint32_t stride = static_cast<uint32_t>(slot->cols + 1);
    size_t idx = 0;
    for (int r = 0; r < slot->rows; ++r) {
      for (int c = 0; c < slot->cols; ++c) {
        uint32_t i0 = static_cast<uint32_t>(r) * stride + static_cast<uint32_t>(c);
        uint32_t i1 = i0 + 1;
        uint32_t i2 = i0 + stride;
        uint32_t i3 = i2 + 1;
        indices[idx++] = i0;
        indices[idx++] = i2;
        indices[idx++] = i1;
        indices[idx++] = i1;
        indices[idx++] = i2;
        indices[idx++] = i3;
      }
    }
  }
  D3D11_BUFFER_DESC vbd = {};
  vbd.ByteWidth = static_cast<UINT>(n_verts * sizeof(WarpVertex));
  vbd.Usage = D3D11_USAGE_DYNAMIC;
  vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
  vbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
  D3D11_BUFFER_DESC ibd = {};
  ibd.ByteWidth = static_cast<UINT>(n_indices * sizeof(uint32_t));
  ibd.Usage = D3D11_USAGE_IMMUTABLE;
  ibd.BindFlags = D3D11_BIND_INDEX_BUFFER;
  D3D11_SUBRESOURCE_DATA ib_init = {indices.data(), 0, 0};

  RtTex cap_tex, blur_a, blur_b, half_a, half_b, qtr_a, qtr_b;
  int hw = sc_w / 2 > 1 ? sc_w / 2 : 1;
  int hh = sc_h / 2 > 1 ? sc_h / 2 : 1;
  int qw = hw / 2 > 1 ? hw / 2 : 1;
  int qh = hh / 2 > 1 ? hh / 2 : 1;

  bool gpu_ok =
      SUCCEEDED(dev->CreateVertexShader(bw_fs_vs_dxbc, sizeof(bw_fs_vs_dxbc), nullptr, &fs_vs)) &&
      SUCCEEDED(dev->CreatePixelShader(bw_copy_ps_dxbc, sizeof(bw_copy_ps_dxbc), nullptr, &copy_ps)) &&
      SUCCEEDED(dev->CreatePixelShader(bw_blur_ps_dxbc, sizeof(bw_blur_ps_dxbc), nullptr, &blur_ps)) &&
      SUCCEEDED(dev->CreateVertexShader(bw_warp_vs_dxbc, sizeof(bw_warp_vs_dxbc), nullptr, &warp_vs)) &&
      SUCCEEDED(dev->CreatePixelShader(bw_warp_ps_dxbc, sizeof(bw_warp_ps_dxbc), nullptr, &warp_ps)) &&
      SUCCEEDED(dev->CreateInputLayout(ied, 2, bw_warp_vs_dxbc, sizeof(bw_warp_vs_dxbc), &warp_layout)) &&
      SUCCEEDED(dev->CreateSamplerState(&sd, &lin_samp)) &&
      SUCCEEDED(dev->CreateRasterizerState(&rsd, &rs_none)) &&
      SUCCEEDED(dev->CreateBlendState(&bsd, &bs_replace)) &&
      make_cb(16, copy_cb) && make_cb(sizeof(BlurCB), blur_cb) && make_cb(sizeof(WarpCB), warp_cb) &&
      SUCCEEDED(dev->CreateBuffer(&vbd, nullptr, &warp_vb)) &&
      SUCCEEDED(dev->CreateBuffer(&ibd, &ib_init, &warp_ib)) &&
      create_rt_tex(dev.Get(), sc_w, sc_h, cap_tex) &&
      create_rt_tex(dev.Get(), sc_w, sc_h, blur_a) &&
      create_rt_tex(dev.Get(), sc_w, sc_h, blur_b) &&
      create_rt_tex(dev.Get(), hw, hh, half_a) &&
      create_rt_tex(dev.Get(), hw, hh, half_b) &&
      create_rt_tex(dev.Get(), qw, qh, qtr_a) &&
      create_rt_tex(dev.Get(), qw, qh, qtr_b);

  if (!gpu_ok) return;

  // 5. Start Windows Graphics Capture on the target monitor (HDR-accurate scRGB R16G16B16A16Float, borderless).
  WgcState wgc;
  wgc.arrived_ev = std::make_shared<EventHandle>(false, false);
  wgc.closed_ev = std::make_shared<EventHandle>(true, false);

  auto make_hstr = [](const wchar_t *lit, HSTRING_HEADER *hdr, HSTRING *hs) -> bool {
    return SUCCEEDED(g_dyn.WindowsCreateStringReference(lit, static_cast<UINT32>(wcslen(lit)), hdr, hs));
  };

  ComPtr<IGraphicsCaptureItemInteropLocal> item_interop;
  ComPtr<IDirect3D11CaptureFramePoolStatics2Local> pool_statics;
  ComPtr<IInspectable> d3d_insp;
  ComPtr<IDirect3DDeviceLocal> winrt_dev;
  HSTRING_HEADER hh1 = {}, hh2 = {};
  HSTRING hs1 = nullptr, hs2 = nullptr;
  BwSizeInt32 cap_size = {};
  constexpr int32_t cap_fmt = 10;  // DirectXPixelFormat_R16G16B16A16Float

  bool wgc_ok =
      wgc.arrived_ev && wgc.arrived_ev->valid() && wgc.closed_ev && wgc.closed_ev->valid() &&
      make_hstr(L"Windows.Graphics.Capture.GraphicsCaptureItem", &hh1, &hs1) &&
      SUCCEEDED(g_dyn.RoGetActivationFactory(hs1, BW_IID_IGraphicsCaptureItemInterop,
                                             reinterpret_cast<void **>(item_interop.GetAddressOf()))) &&
      SUCCEEDED(item_interop->CreateForMonitor(slot->monitor, BW_IID_IGraphicsCaptureItem,
                                               reinterpret_cast<void **>(wgc.item.GetAddressOf()))) &&
      SUCCEEDED(wgc.item->get_Size(&cap_size)) && cap_size.Width > 0 && cap_size.Height > 0 &&
      SUCCEEDED(g_dyn.CreateDirect3D11DeviceFromDXGIDevice(dxgi_dev.Get(), &d3d_insp)) &&
      SUCCEEDED(d3d_insp->QueryInterface(BW_IID_IDirect3DDevice,
                                         reinterpret_cast<void **>(winrt_dev.GetAddressOf()))) &&
      make_hstr(L"Windows.Graphics.Capture.Direct3D11CaptureFramePool", &hh2, &hs2) &&
      SUCCEEDED(g_dyn.RoGetActivationFactory(hs2, BW_IID_IDirect3D11CaptureFramePoolStatics2,
                                             reinterpret_cast<void **>(pool_statics.GetAddressOf()))) &&
      SUCCEEDED(pool_statics->CreateFreeThreaded(winrt_dev.Get(), cap_fmt, 2, cap_size, &wgc.pool)) &&
      SUCCEEDED(wgc.pool->CreateCaptureSession(wgc.item.Get(), &wgc.session));

  if (wgc_ok) {
    ComPtr<IGraphicsCaptureSession2Local> s2;
    ComPtr<IGraphicsCaptureSession3Local> s3;
    // Request cursorless and borderless capture (borderless capture remains subject to OS authorization).
    bool opts_ok =
        SUCCEEDED(wgc.session->QueryInterface(BW_IID_IGraphicsCaptureSession2,
                                              reinterpret_cast<void **>(s2.GetAddressOf()))) &&
        SUCCEEDED(s2->put_IsCursorCaptureEnabled(0)) &&
        SUCCEEDED(wgc.session->QueryInterface(BW_IID_IGraphicsCaptureSession3,
                                              reinterpret_cast<void **>(s3.GetAddressOf()))) &&
        SUCCEEDED(s3->put_IsBorderRequired(0));
    ComPtr<ITypedEventHandlerLocal<IDirect3D11CaptureFramePoolLocal>> on_arrived;
    on_arrived.Attach(new (std::nothrow) EventSignalHandler<IDirect3D11CaptureFramePoolLocal>(
        BW_IID_FrameArrivedHandler, wgc.arrived_ev));
    ComPtr<ITypedEventHandlerLocal<IGraphicsCaptureItemLocal>> on_closed;
    on_closed.Attach(new (std::nothrow) EventSignalHandler<IGraphicsCaptureItemLocal>(
        BW_IID_ItemClosedHandler, wgc.closed_ev));
    wgc_ok = opts_ok && on_arrived && on_closed &&
             SUCCEEDED(wgc.pool->add_FrameArrived(on_arrived.Get(), &wgc.arrived_tok)) &&
             (wgc.has_arrived = true) &&
             SUCCEEDED(wgc.item->add_Closed(on_closed.Get(), &wgc.closed_tok)) &&
             (wgc.has_closed = true) &&
             SUCCEEDED(wgc.session->StartCapture());
  }

  if (!wgc_ok) return;

  LARGE_INTEGER qpf = slot->qpf;
  if (qpf.QuadPart <= 0) QueryPerformanceFrequency(&qpf);
  double sdr_gain = monitor_sdr_gain(slot->monitor);
  LONGLONG next_gain_qpc = 0;
  bool has_capture = false;
  bool currently_visible = false;
  std::vector<WarpVertex> verts(n_verts);
  FrameState cur_frame;

  auto upload_cb = [&](ID3D11Buffer *cb, const void *data, size_t bytes) -> bool {
    D3D11_MAPPED_SUBRESOURCE ms = {};
    if (FAILED(ctx->Map(cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) return false;
    memcpy(ms.pData, data, bytes);
    ctx->Unmap(cb, 0);
    return true;
  };

  auto draw_fs = [&](ID3D11RenderTargetView *rtv, int w, int h, ID3D11PixelShader *ps,
                     ID3D11ShaderResourceView *srv, ID3D11Buffer *cb) {
    D3D11_VIEWPORT vp = {0, 0, static_cast<float>(w), static_cast<float>(h), 0.0f, 1.0f};
    ID3D11ShaderResourceView *null_srv = nullptr;
    ctx->PSSetShaderResources(0, 1, &null_srv);
    ctx->OMSetRenderTargets(1, &rtv, nullptr);
    ctx->RSSetViewports(1, &vp);
    ctx->RSSetState(rs_none.Get());
    float bf[4] = {0, 0, 0, 0};
    ctx->OMSetBlendState(bs_replace.Get(), bf, 0xffffffffu);
    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(fs_vs.Get(), nullptr, 0);
    ctx->PSSetShader(ps, nullptr, 0);
    ctx->PSSetSamplers(0, 1, lin_samp.GetAddressOf());
    ctx->PSSetConstantBuffers(0, 1, &cb);
    ctx->PSSetShaderResources(0, 1, &srv);
    ctx->Draw(3, 0);
    ctx->PSSetShaderResources(0, 1, &null_srv);
  };

  enum FrameCopyResult { FRAME_NONE = 0, FRAME_COPIED = 1, FRAME_FATAL = 2 };
  auto try_copy_latest_frame = [&]() -> FrameCopyResult {
#ifdef INVAR_WIN_BW_TESTING
    // Positive count simulates N transient empty polls before the first WGC frame arrives,
    // without discarding WGC's initial desktop frame (which WGC sends once on a static desktop).
    if (g_test.first_frame_empty_polls.load(std::memory_order_acquire) > 0) {
      g_test.first_frame_empty_polls.fetch_sub(1, std::memory_order_acq_rel);
      return FRAME_NONE;
    }
#endif
    // Drain newest WGC desktop frame (distinguishing S_OK+null empty queue from FAILED(hr)).
    ComPtr<IDirect3D11CaptureFrameLocal> newest;
    for (int i = 0; i < 2; ++i) {
      ComPtr<IDirect3D11CaptureFrameLocal> f;
      HRESULT hr_try = wgc.pool->TryGetNextFrame(&f);
#ifdef INVAR_WIN_BW_TESTING
      if (g_test.inject_failure.load(std::memory_order_acquire) == TEST_FAIL_TRY_GET_NEXT_FRAME) {
        g_test.inject_failure.store(TEST_FAIL_NONE, std::memory_order_release);
        hr_try = E_FAIL;
      }
#endif
      if (FAILED(hr_try)) {
        close_winrt(newest);
        return FRAME_FATAL;
      }
      if (!f) break;
      close_winrt(newest);
      newest = f;
    }
#ifdef INVAR_WIN_BW_TESTING
    // Negative count simulates persistent empty-frame sessions while still draining & closing frames.
    if (g_test.first_frame_empty_polls.load(std::memory_order_acquire) < 0) {
      close_winrt(newest);
      return FRAME_NONE;
    }
#endif
    if (!newest) return FRAME_NONE;

    BwSizeInt32 content = {};
    HRESULT hr_sz = newest->get_ContentSize(&content);
    if (FAILED(hr_sz)) {
      close_winrt(newest);
      return FRAME_FATAL;
    }
    if (content.Width <= 0 || content.Height <= 0) {
      close_winrt(newest);
      return FRAME_NONE;
    }
    bool size_changed = (content.Width != cap_size.Width || content.Height != cap_size.Height);
#ifdef INVAR_WIN_BW_TESTING
    if (g_test.inject_failure.load(std::memory_order_acquire) == TEST_FAIL_SIZE_CHANGE) {
      g_test.inject_failure.store(TEST_FAIL_NONE, std::memory_order_release);
      size_changed = true;
    }
#endif
    if (size_changed) {
      // Fail closed on display/resolution changes so caller reopens with matching HWND/swapchain/DComp size.
      has_capture = false;
      close_winrt(newest);
      return FRAME_FATAL;
    }

    ComPtr<IDirect3DSurfaceLocal> surf;
    ComPtr<IDirect3DDxgiInterfaceAccessLocal> acc;
    ComPtr<ID3D11Texture2D> raw_tex;
    ComPtr<ID3D11ShaderResourceView> raw_srv;
    if (FAILED(newest->get_Surface(&surf)) ||
        FAILED(surf->QueryInterface(BW_IID_IDirect3DDxgiInterfaceAccess,
                                    reinterpret_cast<void **>(acc.GetAddressOf()))) ||
        FAILED(acc->GetInterface(BW_IID_ID3D11Texture2D,
                                 reinterpret_cast<void **>(raw_tex.GetAddressOf()))) ||
        FAILED(dev->CreateShaderResourceView(raw_tex.Get(), nullptr, &raw_srv))) {
      close_winrt(newest);
      return FRAME_FATAL;
    }
    LARGE_INTEGER now_qpc = {};
    QueryPerformanceCounter(&now_qpc);
    if (now_qpc.QuadPart >= next_gain_qpc) {
      sdr_gain = monitor_sdr_gain(slot->monitor);
      next_gain_qpc = now_qpc.QuadPart + qpf.QuadPart;
    }
    float gain_cb[4] = {static_cast<float>(sdr_gain), 0, 0, 0};
    if (!upload_cb(copy_cb.Get(), gain_cb, sizeof(gain_cb))) {
      close_winrt(newest);
      return FRAME_FATAL;
    }
    draw_fs(cap_tex.rtv.Get(), sc_w, sc_h, copy_ps.Get(), raw_srv.Get(), copy_cb.Get());
    has_capture = true;
    close_winrt(newest);
    return FRAME_COPIED;
  };

  // Wait for the first valid desktop frame copied into cap_tex before publishing the handle.
  // Sessions where StartCapture() succeeds but TryGetNextFrame() stays empty fail closed here.
  DWORD first_frame_timeout_ms = 1500;
#ifdef INVAR_WIN_BW_TESTING
  first_frame_timeout_ms = g_test.first_frame_timeout_ms;
#endif
  ULONGLONG first_dl = GetTickCount64() + first_frame_timeout_ms;
  while (WaitForSingleObject(slot->stop_ev->h, 0) == WAIT_TIMEOUT) {
    if (WaitForSingleObject(wgc.closed_ev->h, 0) == WAIT_OBJECT_0) {
      invalidate_slot_on_failure(slot, hwnd);
      return;
    }
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
    if (!mb_win_capture_owner_still_valid(slot->anchor_hwnd, slot->anchor_tid) ||
        (slot->below_hwnd && !mb_win_capture_owner_still_valid(slot->below_hwnd, slot->below_tid))) {
      invalidate_slot_on_failure(slot, hwnd);
      return;
    }
    FrameCopyResult fr = try_copy_latest_frame();
    if (fr == FRAME_COPIED) break;
    if (fr == FRAME_FATAL) {
      invalidate_slot_on_failure(slot, hwnd);
      return;
    }
    ULONGLONG now = GetTickCount64();
    if (now >= first_dl) {
      invalidate_slot_on_failure(slot, hwnd);
      return;
    }
    DWORD rem = static_cast<DWORD>(first_dl - now);
    if (rem > 8) rem = 8;
    HANDLE waits[3] = {slot->stop_ev->h, wgc.closed_ev->h, wgc.arrived_ev->h};
    MsgWaitForMultipleObjects(3, waits, FALSE, rem, QS_ALLINPUT);
  }
  if (!has_capture) {
    invalidate_slot_on_failure(slot, hwnd);
    return;
  }

  // Place warp window once at open time after first frame is ready: directly beneath `below_hwnd` when requested, else topmost.
  if (!mb_win_capture_owner_still_valid(slot->anchor_hwnd, slot->anchor_tid)) {
    invalidate_slot_on_failure(slot, hwnd);
    return;
  }
  HWND insert_after = HWND_TOPMOST;
  if (slot->below_hwnd) {
    if (!mb_win_capture_owner_still_valid(slot->below_hwnd, slot->below_tid)) {
      invalidate_slot_on_failure(slot, hwnd);
      return;
    }
    insert_after = slot->below_hwnd;
  }
  if (!SetWindowPos(hwnd, insert_after, slot->mon_rect.left, slot->mon_rect.top, mon_w, mon_h,
                    SWP_NOACTIVATE | SWP_SHOWWINDOW)) {
    invalidate_slot_on_failure(slot, hwnd);
    return;
  }

  slot->init_ok.store(true, std::memory_order_release);
  slot->ready_ev->signal();

  // 6. Native-refresh-rate render loop.
  bool fatal_error = false;
  while (WaitForSingleObject(slot->stop_ev->h, 0) == WAIT_TIMEOUT) {
    if (WaitForSingleObject(wgc.closed_ev->h, 0) == WAIT_OBJECT_0) {
      fatal_error = true;
      break;
    }

    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }

    // Validate both anchor and below HWNDs remain live; do not re-order z-order per tick so
    // multiple warps below the same window never fight over z-order.
    if (!mb_win_capture_owner_still_valid(slot->anchor_hwnd, slot->anchor_tid) ||
        (slot->below_hwnd && !mb_win_capture_owner_still_valid(slot->below_hwnd, slot->below_tid))) {
      fatal_error = true;
      break;
    }

    if (try_copy_latest_frame() == FRAME_FATAL) {
      fatal_error = true;
      break;
    }

    // Snapshot animation/frame state under SRWLOCK.
    bool should_draw = false;
    bool is_animating = false;
    bool has_rect = false;
    double rx = 0, ry = 0, rw = 0, rh = 0;

    AcquireSRWLockExclusive(&slot->lock);
    has_rect = slot->has_rect;
    rx = slot->rx;
    ry = slot->ry;
    rw = slot->rw;
    rh = slot->rh;
    if (has_capture) {
      if (slot->playing && !slot->play_frames.empty()) {
        LARGE_INTEGER now_qpc = {};
        QueryPerformanceCounter(&now_qpc);
        if (!slot->play_started) {
          slot->play_started = true;
          slot->play_start_qpc = now_qpc.QuadPart;
        }
        double elapsed_ms = static_cast<double>(now_qpc.QuadPart - slot->play_start_qpc) * 1000.0 /
                            static_cast<double>(qpf.QuadPart);
        double t = slot->play_duration_ms > 0.0 ? clamp_d(elapsed_ms / slot->play_duration_ms, 0.0, 1.0) : 1.0;
        sample_interpolated(slot->play_frames, t, cur_frame);
        should_draw = true;
        if (t >= 1.0) {
          slot->playing = false;
          slot->play_started = false;
          slot->play_frames.clear();
          slot->static_frame = cur_frame;
          slot->has_static_frame = true;
        } else {
          is_animating = true;
        }
      } else if (slot->has_static_frame) {
        cur_frame = slot->static_frame;
        should_draw = true;
      }
    }
    ReleaseSRWLockExclusive(&slot->lock);

    bool did_present = false;
    bool want_visible = should_draw && cur_frame.opacity >= HIDE_EPS &&
                        cur_frame.uvs.size() == n_verts * 2;
    if (want_visible) {
      ID3D11ShaderResourceView *warp_src = cap_tex.srv.Get();
      int src_w = sc_w, src_h = sc_h;
      double sigma_px = cur_frame.blur * slot->dpi_scale * slot->sample_scale;
      if (sigma_px >= 0.35) {
        RtTex *pa = &blur_a;
        RtTex *pb = &blur_b;
        ID3D11ShaderResourceView *in_srv = cap_tex.srv.Get();
        float eff_sigma = static_cast<float>(sigma_px);
        if (eff_sigma >= 6.0f) {
          BlurCB id_cb = {};
          id_cb.w0[0] = 1.0f;
          if (!upload_cb(blur_cb.Get(), &id_cb, sizeof(id_cb))) {
            fatal_error = true;
            break;
          }
          draw_fs(half_a.rtv.Get(), half_a.w, half_a.h, blur_ps.Get(), in_srv, blur_cb.Get());
          draw_fs(qtr_a.rtv.Get(), qtr_a.w, qtr_a.h, blur_ps.Get(), half_a.srv.Get(), blur_cb.Get());
          in_srv = qtr_a.srv.Get();
          pa = &qtr_b;
          pb = &qtr_a;
          eff_sigma *= 0.25f;
          src_w = qtr_a.w;
          src_h = qtr_a.h;
        } else if (eff_sigma >= 3.0f) {
          BlurCB id_cb = {};
          id_cb.w0[0] = 1.0f;
          if (!upload_cb(blur_cb.Get(), &id_cb, sizeof(id_cb))) {
            fatal_error = true;
            break;
          }
          draw_fs(half_a.rtv.Get(), half_a.w, half_a.h, blur_ps.Get(), in_srv, blur_cb.Get());
          in_srv = half_a.srv.Get();
          pa = &half_b;
          pb = &half_a;
          eff_sigma *= 0.5f;
          src_w = half_a.w;
          src_h = half_a.h;
        }
        if (eff_sigma > 3.5f) eff_sigma = 3.5f;
        BlurCB hcb, vcb;
        compute_gaussian_9tap(eff_sigma, &hcb, 1.0f / static_cast<float>(src_w), 0.0f);
        if (!upload_cb(blur_cb.Get(), &hcb, sizeof(hcb))) {
          fatal_error = true;
          break;
        }
        draw_fs(pa->rtv.Get(), src_w, src_h, blur_ps.Get(), in_srv, blur_cb.Get());
        compute_gaussian_9tap(eff_sigma, &vcb, 0.0f, 1.0f / static_cast<float>(src_h));
        if (!upload_cb(blur_cb.Get(), &vcb, sizeof(vcb))) {
          fatal_error = true;
          break;
        }
        draw_fs(pb->rtv.Get(), src_w, src_h, blur_ps.Get(), pa->srv.Get(), blur_cb.Get());
        warp_src = pb->srv.Get();
      }

      double log_w = static_cast<double>(mon_w) / slot->dpi_scale;
      double log_h = static_cast<double>(mon_h) / slot->dpi_scale;
      float x0 = -1.0f, x1 = 1.0f, y0 = 1.0f, y1 = -1.0f;
      float u_lo = 0.0f, u_hi = 1.0f, v_lo = 0.0f, v_hi = 1.0f;
      if (has_rect && log_w > 0.0 && log_h > 0.0) {
        u_lo = static_cast<float>(clamp_d(rx / log_w, 0.0, 1.0));
        u_hi = static_cast<float>(clamp_d((rx + rw) / log_w, 0.0, 1.0));
        v_lo = static_cast<float>(clamp_d(ry / log_h, 0.0, 1.0));
        v_hi = static_cast<float>(clamp_d((ry + rh) / log_h, 0.0, 1.0));
        x0 = u_lo * 2.0f - 1.0f;
        x1 = u_hi * 2.0f - 1.0f;
        y0 = 1.0f - v_lo * 2.0f;
        y1 = 1.0f - v_hi * 2.0f;
      }
      int stride = slot->cols + 1;
      for (int r = 0; r <= slot->rows; ++r) {
        float tv = static_cast<float>(r) / static_cast<float>(slot->rows);
        float py = y0 + (y1 - y0) * tv;
        for (int c = 0; c <= slot->cols; ++c) {
          float tu = static_cast<float>(c) / static_cast<float>(slot->cols);
          float px = x0 + (x1 - x0) * tu;
          size_t vi = static_cast<size_t>(r * stride + c);
          float su = cur_frame.uvs[vi * 2];
          float sv = cur_frame.uvs[vi * 2 + 1];
          if (has_rect) {
            su = u_lo + su * (u_hi - u_lo);
            sv = v_lo + sv * (v_hi - v_lo);
          }
          verts[vi] = {px, py, su, sv};
        }
      }
      D3D11_MAPPED_SUBRESOURCE vms = {};
      if (FAILED(ctx->Map(warp_vb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &vms))) {
        fatal_error = true;
        break;
      }
      memcpy(vms.pData, verts.data(), n_verts * sizeof(WarpVertex));
      ctx->Unmap(warp_vb.Get(), 0);

      WarpCB wcb = {};
      wcb.params[0] = static_cast<float>(clamp_d(cur_frame.dim, 0.0, 1.0));
      wcb.params[1] = static_cast<float>(clamp_d(cur_frame.opacity, 0.0, 1.0));
      wcb.params[2] = cur_frame.has_rgb ? 1.0f : 0.0f;
      if (cur_frame.has_rgb && log_w > 0.0 && log_h > 0.0) {
        wcb.rgb_rg[0] = static_cast<float>(cur_frame.rgb[0] / log_w);
        wcb.rgb_rg[1] = static_cast<float>(cur_frame.rgb[1] / log_h);
        wcb.rgb_rg[2] = static_cast<float>(cur_frame.rgb[2] / log_w);
        wcb.rgb_rg[3] = static_cast<float>(cur_frame.rgb[3] / log_h);
        wcb.rgb_b[0] = static_cast<float>(cur_frame.rgb[4] / log_w);
        wcb.rgb_b[1] = static_cast<float>(cur_frame.rgb[5] / log_h);
      }
      wcb.rgb_b[2] = 0.5f / static_cast<float>(src_w);
      wcb.rgb_b[3] = 0.5f / static_cast<float>(src_h);
      if (!upload_cb(warp_cb.Get(), &wcb, sizeof(wcb))) {
        fatal_error = true;
        break;
      }

      ComPtr<ID3D11Texture2D> cur_bb;
      ComPtr<ID3D11RenderTargetView> cur_rtv;
      if (FAILED(swap->GetBuffer(0, BW_IID_ID3D11Texture2D,
                                 reinterpret_cast<void **>(cur_bb.GetAddressOf()))) ||
          FAILED(dev->CreateRenderTargetView(cur_bb.Get(), nullptr, &cur_rtv))) {
        fatal_error = true;
        break;
      }
      const float zero[4] = {0, 0, 0, 0};
      ctx->ClearRenderTargetView(cur_rtv.Get(), zero);
      D3D11_VIEWPORT vp = {0, 0, static_cast<float>(sc_w), static_cast<float>(sc_h), 0.0f, 1.0f};
      ctx->OMSetRenderTargets(1, cur_rtv.GetAddressOf(), nullptr);
      ctx->RSSetViewports(1, &vp);
      ctx->RSSetState(rs_none.Get());
      float bf[4] = {0, 0, 0, 0};
      ctx->OMSetBlendState(bs_replace.Get(), bf, 0xffffffffu);
      UINT vstride = sizeof(WarpVertex), voff = 0;
      ctx->IASetInputLayout(warp_layout.Get());
      ctx->IASetVertexBuffers(0, 1, warp_vb.GetAddressOf(), &vstride, &voff);
      ctx->IASetIndexBuffer(warp_ib.Get(), DXGI_FORMAT_R32_UINT, 0);
      ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      ctx->VSSetShader(warp_vs.Get(), nullptr, 0);
      ctx->PSSetShader(warp_ps.Get(), nullptr, 0);
      ctx->PSSetSamplers(0, 1, lin_samp.GetAddressOf());
      ctx->PSSetConstantBuffers(0, 1, warp_cb.GetAddressOf());
      ctx->PSSetShaderResources(0, 1, &warp_src);
      ctx->DrawIndexed(static_cast<UINT>(n_indices), 0, 0);
      ID3D11ShaderResourceView *null_srv = nullptr;
      ctx->PSSetShaderResources(0, 1, &null_srv);
      HRESULT hr_pres = swap->Present(1, 0);
#ifdef INVAR_WIN_BW_TESTING
      if (g_test.inject_failure.load(std::memory_order_acquire) == TEST_FAIL_PRESENT) {
        g_test.inject_failure.store(TEST_FAIL_NONE, std::memory_order_release);
        hr_pres = DXGI_ERROR_DEVICE_REMOVED;
      }
#endif
      if (FAILED(hr_pres)) {
        fatal_error = true;
        break;
      }
      slot->present_count.fetch_add(1, std::memory_order_release);
      currently_visible = true;
      did_present = true;
    } else if (currently_visible) {
      ComPtr<ID3D11Texture2D> cur_bb;
      ComPtr<ID3D11RenderTargetView> cur_rtv;
      if (FAILED(swap->GetBuffer(0, BW_IID_ID3D11Texture2D,
                                 reinterpret_cast<void **>(cur_bb.GetAddressOf()))) ||
          FAILED(dev->CreateRenderTargetView(cur_bb.Get(), nullptr, &cur_rtv))) {
        fatal_error = true;
        break;
      }
      const float zero[4] = {0, 0, 0, 0};
      ctx->ClearRenderTargetView(cur_rtv.Get(), zero);
      if (FAILED(swap->Present(0, 0))) {
        fatal_error = true;
        break;
      }
      currently_visible = false;
    }

    // Pace the loop whenever we didn't block on VSync Present(1, 0), preventing busy-spin during transparent animation.
    if (!is_animating || !did_present) {
      HANDLE waits[4] = {slot->stop_ev->h, wgc.closed_ev->h, slot->wake_ev->h, wgc.arrived_ev->h};
      DWORD wait_ms = is_animating ? 8 : (has_capture ? 100 : 8);
      MsgWaitForMultipleObjects(4, waits, FALSE, wait_ms, QS_ALLINPUT);
    }
  }

  if (fatal_error) {
    has_capture = false;
    invalidate_slot_on_failure(slot, hwnd);
  }
}

static DWORD WINAPI warp_worker_main(LPVOID param) {
  std::unique_ptr<std::shared_ptr<Slot>> arg(static_cast<std::shared_ptr<Slot> *>(param));
  std::shared_ptr<Slot> slot = *arg;
  arg.reset();

#ifdef INVAR_WIN_BW_TESTING
  if (g_test.mock_worker) {
    run_mock_worker(slot);
  } else {
    run_real_worker(slot);
  }
#else
  run_real_worker(slot);
#endif

  // All WGC/DComp/D3D11/WinRT objects and HWND are already destroyed before restoring owner capture affinity.
  slot->below_excl.release();
  slot->ready_ev->signal();
#ifdef INVAR_WIN_BW_TESTING
  if (g_test.mock_worker_exited_ev) g_test.mock_worker_exited_ev->signal();
#endif
  return 0;
}

static void close_warps_for_window(int32_t wid) {
  if (wid <= 0) return;
  std::vector<std::shared_ptr<Slot>> victims;
  AcquireSRWLockExclusive(&g_slots_lock);
  for (size_t i = 0; i < g_slots.size();) {
    if (g_slots[i] && (g_slots[i]->wid == wid || g_slots[i]->below_wid == wid)) {
      victims.push_back(g_slots[i]);
      g_slots.erase(g_slots.begin() + static_cast<ptrdiff_t>(i));
    } else {
      ++i;
    }
  }
  ReleaseSRWLockExclusive(&g_slots_lock);
  stop_slots_parallel(victims);
}

}  // namespace mb_win_bw

static void mb_backdrop_warp_close_for_window(int32_t wid) {
  mb_win_bw::close_warps_for_window(wid);
}

extern "C" {

int32_t mb_backdrop_warp_supported(void) {
  return mb_win_bw::probe_supported() ? 1 : 0;
}

int32_t mb_backdrop_warp_open_fullscreen(int32_t at_window, int32_t cols, int32_t rows,
                                         int32_t below_wid, double sample_scale) {
  if (!mb_win_bw::probe_supported() || !mb_win_bw::valid_grid(cols, rows)) return 0;

  DWORD anchor_tid = 0;
  HWND anchor = mb_bw_host_window(at_window, &anchor_tid);
  if (!anchor || !mb_win_capture_owner_still_valid(anchor, anchor_tid)) return 0;

  HWND below = nullptr;
  DWORD below_tid = 0;
  if (below_wid >= 0) {
    below = mb_bw_host_window(below_wid, &below_tid);
    if (!below || !mb_win_capture_owner_still_valid(below, below_tid)) return 0;
  }

  HMONITOR mon = MonitorFromWindow(anchor, MONITOR_DEFAULTTONEAREST);
  if (!mon) return 0;

  MONITORINFO mi = {};
  mi.cbSize = sizeof(mi);
  if (!GetMonitorInfoW(mon, &mi)) return 0;

  double dpi_scale = 1.0;
  {
    typedef UINT(WINAPI * GetDpiForWindowFn)(HWND);
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    GetDpiForWindowFn fn = nullptr;
    FARPROC p = u32 ? GetProcAddress(u32, "GetDpiForWindow") : nullptr;
    if (p) {
      memcpy(&fn, &p, sizeof(fn));
      UINT dpi = fn(anchor);
      if (dpi >= 96) dpi_scale = static_cast<double>(dpi) / 96.0;
    }
  }

  std::shared_ptr<mb_win_bw::Slot> s(new (std::nothrow) mb_win_bw::Slot());
  if (!s) return 0;
  s->wid = at_window;
  s->below_wid = below_wid;
  s->cols = cols;
  s->rows = rows;
  s->sample_scale = mb_win_bw::clamp_d(sample_scale, 0.25, 1.0);
  s->anchor_hwnd = anchor;
  s->anchor_tid = anchor_tid;
  s->below_hwnd = below;
  s->below_tid = below_tid;
  s->want_topmost = below ? ((GetWindowLongPtrW(below, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0) : true;
  s->monitor = mon;
  s->mon_rect = mi.rcMonitor;
  s->dpi_scale = dpi_scale;
  QueryPerformanceFrequency(&s->qpf);
  s->stop_ev = std::make_shared<mb_win_bw::EventHandle>(true, false);
  s->wake_ev = std::make_shared<mb_win_bw::EventHandle>(false, false);
  s->ready_ev = std::make_shared<mb_win_bw::EventHandle>(true, false);
  if (!s->stop_ev || !s->stop_ev->valid() || !s->wake_ev || !s->wake_ev->valid() || !s->ready_ev ||
      !s->ready_ev->valid()) {
    return 0;
  }

  // Exclude `below` (sitting above the warp overlay) before starting WGC; fail closed if exclusion fails.
  if (below && !s->below_excl.acquire(below, below_tid)) {
    return 0;
  }

  AcquireSRWLockExclusive(&mb_win_bw::g_slots_lock);
  int32_t h = mb_win_bw::g_next_handle++;
  if (mb_win_bw::g_next_handle <= 0) mb_win_bw::g_next_handle = 1;
  ReleaseSRWLockExclusive(&mb_win_bw::g_slots_lock);
  s->handle = h;

  auto *thread_arg = new (std::nothrow) std::shared_ptr<mb_win_bw::Slot>(s);
  if (!thread_arg) return 0;

  s->thread = CreateThread(nullptr, 0, mb_win_bw::warp_worker_main, thread_arg, 0, nullptr);
  if (!s->thread) {
    delete thread_arg;
    return 0;
  }

  DWORD init_wait_ms = 2500;
#ifdef INVAR_WIN_BW_TESTING
  init_wait_ms = mb_win_bw::g_test.init_wait_ms;
#endif
  WaitForSingleObject(s->ready_ev->h, init_wait_ms);
  if (!s->init_ok.load(std::memory_order_acquire) || s->dead.load(std::memory_order_acquire)) {
    // Bounded short grace wait (worker retains shared_ptr<Slot> and completes teardown off-thread if stuck).
    mb_win_bw::stop_and_wait_slot(s, 500);
    return 0;
  }

  AcquireSRWLockExclusive(&mb_win_bw::g_slots_lock);
  if (s->dead.load(std::memory_order_acquire)) {
    ReleaseSRWLockExclusive(&mb_win_bw::g_slots_lock);
    mb_win_bw::stop_and_wait_slot(s, 500);
    return 0;
  }
  mb_win_bw::g_slots.push_back(s);
  ReleaseSRWLockExclusive(&mb_win_bw::g_slots_lock);
  return h;
}

void mb_backdrop_warp_set_rect(int32_t handle, double x, double y, double w, double h) {
  if (!isfinite(x) || !isfinite(y) || !isfinite(w) || !isfinite(h)) return;
  std::shared_ptr<mb_win_bw::Slot> s = mb_win_bw::find_slot_copy(handle);
  if (s && !s->dead.load(std::memory_order_acquire)) {
    AcquireSRWLockExclusive(&s->lock);
    s->has_rect = true;
    s->rx = x;
    s->ry = y;
    s->rw = w < 0.0 ? 0.0 : w;
    s->rh = h < 0.0 ? 0.0 : h;
    ReleaseSRWLockExclusive(&s->lock);
    s->wake_ev->signal();
  }
}

int32_t mb_backdrop_warp_set_frame_rgb(int32_t handle, int32_t cols, int32_t rows,
                                       const float *src_uvs, double blur, double dim, double opacity,
                                       const double *rgb_offsets) {
  if (!src_uvs || !mb_win_bw::valid_grid(cols, rows)) return 0;
  std::shared_ptr<mb_win_bw::Slot> s = mb_win_bw::find_slot_copy(handle);
  if (!s || s->dead.load(std::memory_order_acquire) || s->cols != cols || s->rows != rows) return 0;

  size_t n_floats = static_cast<size_t>(cols + 1) * static_cast<size_t>(rows + 1) * 2;
  mb_win_bw::FrameState fr;
  fr.uvs.resize(n_floats);
  for (size_t i = 0; i < n_floats; ++i) fr.uvs[i] = mb_win_bw::sanitize_f(src_uvs[i]);
  fr.blur = (isfinite(blur) && blur > 0.0) ? blur : 0.0;
  fr.dim = mb_win_bw::clamp_d(dim, 0.0, 1.0);
  fr.opacity = mb_win_bw::clamp_d(opacity, 0.0, 1.0);
  if (rgb_offsets) {
    for (int k = 0; k < 6; ++k) {
      double v = isfinite(rgb_offsets[k]) ? rgb_offsets[k] : 0.0;
      fr.rgb[k] = v;
      if (v != 0.0) fr.has_rgb = true;
    }
  }

  if (s->dead.load(std::memory_order_acquire)) return 0;
  AcquireSRWLockExclusive(&s->lock);
  s->playing = false;
  s->play_started = false;
  s->play_frames.clear();
  s->static_frame = std::move(fr);
  s->has_static_frame = true;
  ReleaseSRWLockExclusive(&s->lock);
  s->wake_ev->signal();
  return 1;
}

int32_t mb_backdrop_warp_set_frame(int32_t handle, int32_t cols, int32_t rows,
                                   const float *src_uvs, double blur, double dim, double opacity) {
  return mb_backdrop_warp_set_frame_rgb(handle, cols, rows, src_uvs, blur, dim, opacity, nullptr);
}

int32_t mb_backdrop_warp_play_rgb(int32_t handle, int32_t cols, int32_t rows, int32_t frame_count,
                                  const float *src_uvs, const double *bdo, const double *rgb_offsets,
                                  double duration_ms) {
  if (!src_uvs || !bdo || frame_count < 1 || frame_count > mb_win_bw::MAX_FRAMES ||
      !mb_win_bw::valid_grid(cols, rows) || !(duration_ms > 0.0) || !isfinite(duration_ms))
    return 0;
  int64_t verts_per = static_cast<int64_t>(cols + 1) * static_cast<int64_t>(rows + 1);
  if (static_cast<int64_t>(frame_count) * verts_per > mb_win_bw::MAX_TOTAL_VERTS) return 0;
  std::shared_ptr<mb_win_bw::Slot> s = mb_win_bw::find_slot_copy(handle);
  if (!s || s->dead.load(std::memory_order_acquire) || s->cols != cols || s->rows != rows) return 0;
  if (frame_count == 1) {
    return mb_backdrop_warp_set_frame_rgb(handle, cols, rows, src_uvs, bdo[0], bdo[1], bdo[2], rgb_offsets);
  }

  size_t n_floats = static_cast<size_t>(verts_per) * 2;
  std::vector<mb_win_bw::FrameState> frames(static_cast<size_t>(frame_count));
  for (int i = 0; i < frame_count; ++i) {
    auto &fr = frames[static_cast<size_t>(i)];
    fr.uvs.resize(n_floats);
    const float *base = src_uvs + static_cast<size_t>(i) * n_floats;
    for (size_t j = 0; j < n_floats; ++j) fr.uvs[j] = mb_win_bw::sanitize_f(base[j]);
    double blur = bdo[i * 3];
    fr.blur = (isfinite(blur) && blur > 0.0) ? blur : 0.0;
    fr.dim = mb_win_bw::clamp_d(bdo[i * 3 + 1], 0.0, 1.0);
    fr.opacity = mb_win_bw::clamp_d(bdo[i * 3 + 2], 0.0, 1.0);
    if (rgb_offsets) {
      const double *rb = rgb_offsets + static_cast<size_t>(i) * 6;
      for (int k = 0; k < 6; ++k) {
        double v = isfinite(rb[k]) ? rb[k] : 0.0;
        fr.rgb[k] = v;
        if (v != 0.0) fr.has_rgb = true;
      }
    }
  }

  if (s->dead.load(std::memory_order_acquire)) return 0;
  AcquireSRWLockExclusive(&s->lock);
  s->play_frames = std::move(frames);
  s->play_duration_ms = duration_ms;
  s->play_started = false;
  s->playing = true;
  ReleaseSRWLockExclusive(&s->lock);
  s->wake_ev->signal();
  return 1;
}

int32_t mb_backdrop_warp_play(int32_t handle, int32_t cols, int32_t rows, int32_t frame_count,
                              const float *src_uvs, const double *bdo, double duration_ms) {
  return mb_backdrop_warp_play_rgb(handle, cols, rows, frame_count, src_uvs, bdo, nullptr, duration_ms);
}

void mb_backdrop_warp_stop(int32_t handle) {
  std::shared_ptr<mb_win_bw::Slot> s = mb_win_bw::find_slot_copy(handle);
  if (!s || s->dead.load(std::memory_order_acquire)) return;
  AcquireSRWLockExclusive(&s->lock);
  if (s->playing && !s->play_frames.empty()) {
    double t = 0.0;
    if (s->play_started) {
      if (s->play_duration_ms > 0.0 && s->qpf.QuadPart > 0) {
        LARGE_INTEGER now_qpc = {};
        QueryPerformanceCounter(&now_qpc);
        double elapsed_ms = static_cast<double>(now_qpc.QuadPart - s->play_start_qpc) * 1000.0 /
                            static_cast<double>(s->qpf.QuadPart);
        t = mb_win_bw::clamp_d(elapsed_ms / s->play_duration_ms, 0.0, 1.0);
      } else {
        t = 1.0;
      }
    }
    mb_win_bw::FrameState frozen;
    mb_win_bw::sample_interpolated(s->play_frames, t, frozen);
    s->static_frame = std::move(frozen);
    s->has_static_frame = true;
    s->playing = false;
    s->play_started = false;
    s->play_frames.clear();
  }
  ReleaseSRWLockExclusive(&s->lock);
  s->wake_ev->signal();
}

void mb_backdrop_warp_close(int32_t handle) {
  std::shared_ptr<mb_win_bw::Slot> victim;
  AcquireSRWLockExclusive(&mb_win_bw::g_slots_lock);
  for (size_t i = 0; i < mb_win_bw::g_slots.size(); ++i) {
    if (mb_win_bw::g_slots[i] && mb_win_bw::g_slots[i]->handle == handle) {
      victim = mb_win_bw::g_slots[i];
      mb_win_bw::g_slots.erase(mb_win_bw::g_slots.begin() + static_cast<ptrdiff_t>(i));
      break;
    }
  }
  ReleaseSRWLockExclusive(&mb_win_bw::g_slots_lock);
  mb_win_bw::stop_and_wait_slot(victim);
}

}  // extern "C"

#endif
