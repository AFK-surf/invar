// A window-wide DWM material would show through the transparent corners of a popup.
// Keep the material on the lower target, under the renderer's topmost DirectComposition target.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <roapi.h>
#include <dxgi1_2.h>
#include <windows.ui.viewmanagement.h>
#include <wrl.h>
#include <wrl/wrappers/corewrappers.h>
#include <windows.ui.composition.h>
#include <windows.ui.composition.desktop.h>
#include <windows.ui.composition.interop.h>
#include <windows.graphics.effects.interop.h>
#include <DispatcherQueue.h>
#include <initguid.h>
#include <d2d1effects.h>
#include <stdio.h>
#include "win_render.h"
#include "win_panel_backdrop.h"

#pragma comment(lib, "runtimeobject.lib")

namespace {
using namespace Microsoft::WRL;
using Microsoft::WRL::Wrappers::HString;
using Microsoft::WRL::Wrappers::HStringReference;
namespace comp = ABI::Windows::UI::Composition;
namespace fx = ABI::Windows::Graphics::Effects;
namespace foundation = ABI::Windows::Foundation;
namespace system_api = ABI::Windows::System;

// ExitProcess runs this file's thread_local destructor from a TLS callback under the loader lock,
// after WinRT and CoreMessaging may have begun to unload: no Release, ShutdownQueueAsync or
// RoUninitialize may run there. ntdll says whether that is under way; the lookup is made before
// any teardown (PanelThread::start) so the destructor itself never loads or locks anything.
using RtlShutdownFn = BOOLEAN(NTAPI *)(void);
static void *volatile g_rtl_shutdown_fn = nullptr;

static RtlShutdownFn panel_rtl_shutdown_fn() noexcept {
  void *p = InterlockedCompareExchangePointer(&g_rtl_shutdown_fn, nullptr, nullptr);
  if (!p) {
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (ntdll) {
      p = reinterpret_cast<void *>(GetProcAddress(ntdll, "RtlDllShutdownInProgress"));
      if (p) InterlockedExchangePointer(&g_rtl_shutdown_fn, p);
    }
  }
  return reinterpret_cast<RtlShutdownFn>(p);
}

// (only reads what start() cached: nothing here loads a module or takes a lock)
static bool process_shutting_down() noexcept {
  auto fn = reinterpret_cast<RtlShutdownFn>(InterlockedCompareExchangePointer(&g_rtl_shutdown_fn, nullptr, nullptr));
  return fn ? (fn() != FALSE) : false;
}

#ifdef MB_WIN_PANEL_TEST
using PanelDtorCb = void (*)(int shutting_down, int had_live);
static void *volatile g_dtor_cb = nullptr;
#endif

#define PANEL_TRY(call) do { HRESULT result_ = (call); if (FAILED(result_)) { \
  fprintf(stderr, "panel backdrop: %s failed (0x%08lx)\n", #call, (unsigned long)result_); return result_; \
} } while (0)

// HostBackdropBrush samples the unblurred desktop behind the window.
// Chain GaussianBlur (WinUI Transient Acrylic radius, 30 DIPs, balanced, hard border to avoid
// transparent edge bleed) into Saturation 1 so panels control their own tint without color shift.
static constexpr float kBackdropBlurStdDev = 30.0f;
static constexpr float kBackdropSaturation = 1.0f;

class GaussianBlur final : public RuntimeClass<RuntimeClassFlags<WinRtClassicComMix | InhibitFtmBase>,
                                               fx::IGraphicsEffect, fx::IGraphicsEffectSource,
                                               fx::IGraphicsEffectD2D1Interop, FtmBase> {
  InspectableClass(L"Invar.HostBackdropGaussianBlur", BaseTrust);
  HString name;
 public:
  ComPtr<fx::IGraphicsEffectSource> source;
  ComPtr<foundation::IPropertyValue> std_deviation;
  ComPtr<foundation::IPropertyValue> optimization;
  ComPtr<foundation::IPropertyValue> border_mode;
  IFACEMETHODIMP get_Name(HSTRING *out) noexcept override { return name.CopyTo(out); }
  IFACEMETHODIMP put_Name(HSTRING value) noexcept override { return name.Set(value); }
  IFACEMETHODIMP GetEffectId(GUID *id) noexcept override { *id = CLSID_D2D1GaussianBlur; return S_OK; }
  IFACEMETHODIMP GetNamedPropertyMapping(LPCWSTR key, UINT *index,
                                         fx::GRAPHICS_EFFECT_PROPERTY_MAPPING *map) noexcept override {
    if (!key || !index || !map) return E_INVALIDARG;
    if (_wcsicmp(key, L"BlurAmount") == 0) {
      *index = D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION;
    } else if (_wcsicmp(key, L"Optimization") == 0) {
      *index = D2D1_GAUSSIANBLUR_PROP_OPTIMIZATION;
    } else if (_wcsicmp(key, L"BorderMode") == 0) {
      *index = D2D1_GAUSSIANBLUR_PROP_BORDER_MODE;
    } else {
      return E_INVALIDARG;
    }
    *map = fx::GRAPHICS_EFFECT_PROPERTY_MAPPING_DIRECT;
    return S_OK;
  }
  IFACEMETHODIMP GetPropertyCount(UINT *count) noexcept override { *count = 3; return S_OK; }
  IFACEMETHODIMP GetProperty(UINT index, foundation::IPropertyValue **out) noexcept override {
    switch (index) {
      case D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION: return std_deviation.CopyTo(out);
      case D2D1_GAUSSIANBLUR_PROP_OPTIMIZATION: return optimization.CopyTo(out);
      case D2D1_GAUSSIANBLUR_PROP_BORDER_MODE: return border_mode.CopyTo(out);
      default: return E_BOUNDS;
    }
  }
  IFACEMETHODIMP GetSourceCount(UINT *count) noexcept override { *count = 1; return S_OK; }
  IFACEMETHODIMP GetSource(UINT index, fx::IGraphicsEffectSource **out) noexcept override {
    return index ? E_BOUNDS : source.CopyTo(out);
  }
};

class Saturation final : public RuntimeClass<RuntimeClassFlags<WinRtClassicComMix | InhibitFtmBase>,
                                             fx::IGraphicsEffect, fx::IGraphicsEffectSource,
                                             fx::IGraphicsEffectD2D1Interop, FtmBase> {
  InspectableClass(L"Invar.HostBackdropSaturation", BaseTrust);
  HString name;
 public:
  ComPtr<fx::IGraphicsEffectSource> source;
  ComPtr<foundation::IPropertyValue> amount;
  IFACEMETHODIMP get_Name(HSTRING *out) noexcept override { return name.CopyTo(out); }
  IFACEMETHODIMP put_Name(HSTRING value) noexcept override { return name.Set(value); }
  IFACEMETHODIMP GetEffectId(GUID *id) noexcept override { *id = CLSID_D2D1Saturation; return S_OK; }
  IFACEMETHODIMP GetNamedPropertyMapping(LPCWSTR key, UINT *index, fx::GRAPHICS_EFFECT_PROPERTY_MAPPING *map) noexcept override {
    if (!key || !index || !map || _wcsicmp(key, L"Saturation") != 0) return E_INVALIDARG;
    *index = 0;
    *map = fx::GRAPHICS_EFFECT_PROPERTY_MAPPING_DIRECT;
    return S_OK;
  }
  IFACEMETHODIMP GetPropertyCount(UINT *count) noexcept override { *count = 1; return S_OK; }
  IFACEMETHODIMP GetProperty(UINT index, foundation::IPropertyValue **out) noexcept override {
    return index ? E_BOUNDS : amount.CopyTo(out);
  }
  IFACEMETHODIMP GetSourceCount(UINT *count) noexcept override { *count = 1; return S_OK; }
  IFACEMETHODIMP GetSource(UINT index, fx::IGraphicsEffectSource **out) noexcept override {
    return index ? E_BOUNDS : source.CopyTo(out);
  }
};

static HRESULT build_backdrop_effect(fx::IGraphicsEffectSource *source_param,
                                     ComPtr<fx::IGraphicsEffect> *out_effect) {
  if (!source_param || !out_effect) return E_INVALIDARG;
  ComPtr<foundation::IPropertyValueStatics> values;
  PANEL_TRY(RoGetActivationFactory(HStringReference(RuntimeClass_Windows_Foundation_PropertyValue).Get(),
                                   IID_PPV_ARGS(&values)));
  auto blur = Make<GaussianBlur>();
  if (!blur) return E_OUTOFMEMORY;
  blur->source = source_param;
  ComPtr<IInspectable> std_dev_val, opt_val, border_val, sat_val;
  PANEL_TRY(values->CreateSingle(kBackdropBlurStdDev, &std_dev_val));
  PANEL_TRY(std_dev_val.As(&blur->std_deviation));
  PANEL_TRY(values->CreateUInt32(static_cast<UINT32>(D2D1_GAUSSIANBLUR_OPTIMIZATION_BALANCED), &opt_val));
  PANEL_TRY(opt_val.As(&blur->optimization));
  PANEL_TRY(values->CreateUInt32(static_cast<UINT32>(D2D1_BORDER_MODE_HARD), &border_val));
  PANEL_TRY(border_val.As(&blur->border_mode));

  auto effect = Make<Saturation>();
  if (!effect) return E_OUTOFMEMORY;
  PANEL_TRY(blur.As(&effect->source));
  PANEL_TRY(values->CreateSingle(kBackdropSaturation, &sat_val));
  PANEL_TRY(sat_val.As(&effect->amount));
  return effect.As(out_effect);
}

struct Panel {
  HWND hwnd = nullptr;
  ComPtr<comp::ICompositionTarget> target;
  ComPtr<comp::IVisual> visual;
  ComPtr<comp::ICompositionRoundedRectangleGeometry> geometry;
  ComPtr<comp::ICompositionEffectFactory> factory;

  // Process exit: drop the references without releasing them (the process is going away).
  void detach_for_shutdown() noexcept {
    hwnd = nullptr;
    (void)target.Detach();
    (void)visual.Detach();
    (void)geometry.Detach();
    (void)factory.Detach();
  }

  int status() const {
    comp::CompositionEffectFactoryLoadStatus state;
    if (!factory || FAILED(factory->get_LoadStatus(&state))) return -1;
    if (state == comp::CompositionEffectFactoryLoadStatus_Pending) return 0;
    return state == comp::CompositionEffectFactoryLoadStatus_Success ? 1 : -1;
  }

  HRESULT resize_rect(int sw, int sh, float x, float y, float w, float h, float radius) {
    using foundation::Numerics::Vector2;
    if (sw <= 0 || sh <= 0 || !(w > 0.0f) || !(h > 0.0f)) return E_INVALIDARG;
    if (x - x != 0.0f || y - y != 0.0f || w - w != 0.0f || h - h != 0.0f) return E_INVALIDARG;
    float limit = 0.5f * (w < h ? w : h);
    float r = (radius > 0.0f && radius - radius == 0.0f) ? (radius < limit ? radius : limit) : 0.0f;
    PANEL_TRY(visual->put_Size(Vector2{(float)sw, (float)sh}));
    PANEL_TRY(geometry->put_Offset(Vector2{x, y}));
    PANEL_TRY(geometry->put_Size(Vector2{w, h}));
    return geometry->put_CornerRadius(Vector2{r, r});
  }

  HRESULT attach(comp::ICompositor *owner, int sw, int sh, float x, float y, float w, float h, float radius) {
    ComPtr<comp::Desktop::ICompositorDesktopInterop> desktop;
    PANEL_TRY(owner->QueryInterface(IID_PPV_ARGS(&desktop)));
    ComPtr<comp::Desktop::IDesktopWindowTarget> lower;
    PANEL_TRY(desktop->CreateDesktopWindowTarget(hwnd, FALSE, &lower));
    PANEL_TRY(lower.As(&target));

    ComPtr<comp::ISpriteVisual> sprite;
    PANEL_TRY(owner->CreateSpriteVisual(&sprite));
    PANEL_TRY(sprite.As(&visual));
    ComPtr<comp::ICompositor5> shapes;
    ComPtr<comp::ICompositor6> clips;
    PANEL_TRY(owner->QueryInterface(IID_PPV_ARGS(&shapes)));
    PANEL_TRY(owner->QueryInterface(IID_PPV_ARGS(&clips)));
    PANEL_TRY(shapes->CreateRoundedRectangleGeometry(&geometry));
    PANEL_TRY(resize_rect(sw, sh, x, y, w, h, radius));
    ComPtr<comp::ICompositionGeometry> shape;
    ComPtr<comp::ICompositionGeometricClip> rounded;
    ComPtr<comp::ICompositionClip> clip;
    PANEL_TRY(geometry.As(&shape));
    PANEL_TRY(clips->CreateGeometricClipWithGeometry(shape.Get(), &rounded));
    PANEL_TRY(rounded.As(&clip));
    PANEL_TRY(visual->put_BorderMode(comp::CompositionBorderMode_Soft));
    PANEL_TRY(visual->put_Clip(clip.Get()));

    ComPtr<comp::ICompositor3> brushes;
    ComPtr<comp::ICompositionBackdropBrush> backdrop;
    ComPtr<comp::ICompositionBrush> input, output;
    PANEL_TRY(owner->QueryInterface(IID_PPV_ARGS(&brushes)));
    PANEL_TRY(brushes->CreateHostBackdropBrush(&backdrop));
    PANEL_TRY(backdrop.As(&input));
    ComPtr<comp::ICompositionEffectSourceParameterFactory> parameters;
    PANEL_TRY(RoGetActivationFactory(HStringReference(RuntimeClass_Windows_UI_Composition_CompositionEffectSourceParameter).Get(),
                                     IID_PPV_ARGS(&parameters)));
    HStringReference key(L"Backdrop");
    ComPtr<comp::ICompositionEffectSourceParameter> parameter;
    PANEL_TRY(parameters->Create(key.Get(), &parameter));
    ComPtr<fx::IGraphicsEffectSource> parameter_source;
    PANEL_TRY(parameter.As(&parameter_source));
    ComPtr<fx::IGraphicsEffect> effect;
    PANEL_TRY(build_backdrop_effect(parameter_source.Get(), &effect));
    PANEL_TRY(owner->CreateEffectFactory(effect.Get(), &factory));
    if (status() < 0) {
      HRESULT error = E_FAIL;
      factory->get_ExtendedError(&error);
      return FAILED(error) ? error : E_FAIL;
    }
    ComPtr<comp::ICompositionEffectBrush> brush;
    PANEL_TRY(factory->CreateBrush(&brush));
    PANEL_TRY(brush->SetSourceParameter(key.Get(), input.Get()));
    PANEL_TRY(brush.As(&output));
    PANEL_TRY(sprite->put_Brush(output.Get()));
    return target->put_Root(visual.Get());
  }
};

// A queue shuts down asynchronously. Keep it alive across the last close and an immediate reopen
// on this thread. A queue provided by the embedding app is never shut down here.
struct PanelThread {
  ComPtr<system_api::IDispatcherQueueController> controller;
  ComPtr<comp::ICompositor> compositor;
  bool initialized = false;
  Panel panels[MB_WINS];

  HRESULT start() {
    if (!panel_rtl_shutdown_fn()) return E_UNEXPECTED;
    if (compositor) return S_OK;
    if (!initialized) {
      PANEL_TRY(RoInitialize(RO_INIT_SINGLETHREADED));
      initialized = true;
    }
    ComPtr<system_api::IDispatcherQueueStatics> queues;
    ComPtr<system_api::IDispatcherQueue> queue;
    PANEL_TRY(RoGetActivationFactory(HStringReference(RuntimeClass_Windows_System_DispatcherQueue).Get(),
                                     IID_PPV_ARGS(&queues)));
    PANEL_TRY(queues->GetForCurrentThread(&queue));
    if (!queue && !controller) {
      // Older systems need to start even when the dispatcher queue export is absent.
      static HMODULE messaging = LoadLibraryExW(L"CoreMessaging.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
      if (!messaging) return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
      using CreateQueue = decltype(&CreateDispatcherQueueController);
      static CreateQueue create = reinterpret_cast<CreateQueue>(GetProcAddress(messaging, "CreateDispatcherQueueController"));
      if (!create) return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
      DispatcherQueueOptions options = {sizeof options, DQTYPE_THREAD_CURRENT, DQTAT_COM_NONE};
      PANEL_TRY(create(options, &controller));
    }
    ComPtr<IInspectable> instance;
    PANEL_TRY(RoActivateInstance(HStringReference(RuntimeClass_Windows_UI_Composition_Compositor).Get(), &instance));
    return instance.As(&compositor);
  }

  bool has_live_resources() const noexcept {
    if (controller || compositor || initialized) return true;
    for (const auto &p : panels)
      if (p.hwnd || p.target || p.visual || p.geometry || p.factory) return true;
    return false;
  }

  void teardown(bool shutting_down) noexcept {
    if (!has_live_resources()) return;
    if (shutting_down) {
      for (auto &p : panels) p.detach_for_shutdown();
      (void)compositor.Detach();
      (void)controller.Detach();
      initialized = false;
      return;
    }
    for (auto &p : panels) {
      if (p.target) {
        p.target->put_Root(nullptr);
        ComPtr<foundation::IClosable> close;
        if (SUCCEEDED(p.target.As(&close))) close->Close();
      }
      p = Panel{};
    }
    compositor.Reset();
    if (controller) {
      ComPtr<foundation::IAsyncAction> action;
      controller->ShutdownQueueAsync(&action);
      controller.Reset();
    }
    if (initialized) {
      RoUninitialize();
      initialized = false;
    }
  }

  ~PanelThread() {
    if (!has_live_resources()) return;
    bool shutting_down = process_shutting_down();
    teardown(shutting_down);
#ifdef MB_WIN_PANEL_TEST
    auto cb = reinterpret_cast<PanelDtorCb>(InterlockedCompareExchangePointer(&g_dtor_cb, nullptr, nullptr));
    if (cb) cb(shutting_down ? 1 : 0, 1);
#endif
  }

  Panel *find(HWND hwnd) {
    for (auto &p : panels) if (p.hwnd == hwnd) return &p;
    return nullptr;
  }
};
thread_local PanelThread current;
}  // namespace

extern "C" void mb_win_panel_backdrop_release(HWND hwnd) {
  Panel *p = hwnd ? current.find(hwnd) : nullptr;
  if (!p) return;
  if (p->target) {
    p->target->put_Root(nullptr);
    ComPtr<foundation::IClosable> close;
    if (SUCCEEDED(p->target.As(&close))) close->Close();
  }
  *p = Panel{};
}

// HostBackdropBrush can attach successfully yet return opaque black on a basic display
// adapter. Reject it before adding a lower visual to the window. Only checks that hold in a
// plain Win32 process: CompositionCapabilities.GetForCurrentView needs a CoreWindow.
// The answer is kept per thread until settings, display, power or the device change.
static thread_local int cached_support = -1;
static thread_local uint64_t cached_support_dev_gen = 0;

extern "C" void mb_win_panel_backdrop_invalidate_support(void) { cached_support = -1; }

static int probe_support(void) {
  if (mb_render_is_software_fallback() || GetSystemMetrics(SM_REMOTESESSION)) return 0;
  SYSTEM_POWER_STATUS power = {};
  if (GetSystemPowerStatus(&power) && power.SystemStatusFlag == 1) return 0;
  ComPtr<IDXGIFactory1> factory;
  ComPtr<IDXGIAdapter1> primary;
  DXGI_ADAPTER_DESC1 desc = {};
  if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) ||
      FAILED(factory->EnumAdapters1(0, &primary)) || FAILED(primary->GetDesc1(&desc)) ||
      (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) || (desc.VendorId == 0x1414 && desc.DeviceId == 0x008c)) return 0;

  if (FAILED(current.start())) return 0;
  ComPtr<IInspectable> settings;
  ComPtr<ABI::Windows::UI::ViewManagement::IUISettings4> effects;
  boolean enabled = false;
  return SUCCEEDED(RoActivateInstance(HStringReference(RuntimeClass_Windows_UI_ViewManagement_UISettings).Get(), &settings)) &&
         SUCCEEDED(settings.As(&effects)) && SUCCEEDED(effects->get_AdvancedEffectsEnabled(&enabled)) && enabled;
}

extern "C" int mb_win_panel_backdrop_supported(void) {
  uint64_t gen = mb_render_device_gen();
  if (cached_support < 0 || cached_support_dev_gen != gen) {
    cached_support = probe_support();
    cached_support_dev_gen = gen;
  }
  return cached_support;
}

extern "C" int mb_win_panel_backdrop_status(HWND hwnd) {
  Panel *p = hwnd ? current.find(hwnd) : nullptr;
  return p ? p->status() : -1;
}

extern "C" void mb_win_panel_backdrop_resize_rect(HWND hwnd, int sw, int sh, float x, float y, float w, float h,
                                                  float radius_px) {
  Panel *p = hwnd ? current.find(hwnd) : nullptr;
  if (p && sw > 0 && sh > 0 && w > 0.0f && h > 0.0f) p->resize_rect(sw, sh, x, y, w, h, radius_px);
}

extern "C" void mb_win_panel_backdrop_resize(HWND hwnd, int w, int h, float radius_px) {
  mb_win_panel_backdrop_resize_rect(hwnd, w, h, 0.0f, 0.0f, (float)w, (float)h, radius_px);
}

static int attach_panel_rect(HWND hwnd, int sw, int sh, float x, float y, float w, float h, float radius_px) {
  if (!hwnd || sw <= 0 || sh <= 0 || x - x != 0.0f || y - y != 0.0f || w - w != 0.0f || h - h != 0.0f ||
      radius_px - radius_px != 0.0f || !(w > 0.0f) || !(h > 0.0f))
    return 0;
  Panel *p = current.find(hwnd);
  if (p && p->status() >= 0 && SUCCEEDED(p->resize_rect(sw, sh, x, y, w, h, radius_px))) return 1;
  if (p) mb_win_panel_backdrop_release(hwnd);
  p = current.find(nullptr);
  if (!p) return 0;
  p->hwnd = hwnd;
  HRESULT hr = current.start();
  if (SUCCEEDED(hr)) hr = p->attach(current.compositor.Get(), sw, sh, x, y, w, h, radius_px);
  if (FAILED(hr)) {
    fprintf(stderr, "panel backdrop: activation failed (0x%08lx)\n", (unsigned long)hr);
    mb_win_panel_backdrop_release(hwnd);
    return 0;
  }
  return 1;
}

extern "C" int mb_win_panel_backdrop_set_rect(HWND hwnd, int sw, int sh, float x, float y, float w, float h,
                                              float radius_px, int active) {
  if (!active || !mb_win_panel_backdrop_supported()) {
    mb_win_panel_backdrop_release(hwnd);
    return !active;
  }
  return attach_panel_rect(hwnd, sw, sh, x, y, w, h, radius_px);
}

extern "C" int mb_win_panel_backdrop_set(HWND hwnd, int w, int h, float radius_px, int active) {
  return mb_win_panel_backdrop_set_rect(hwnd, w, h, 0.0f, 0.0f, (float)w, (float)h, radius_px, active);
}

#ifdef MB_WIN_PANEL_TEST
// Told, after each teardown of a thread that held anything, whether it ran during process exit.
// The callback may run under the loader lock: raw Win32 only.
extern "C" HRESULT mb_win_panel_backdrop_test_create_effect(IUnknown *source_param, IUnknown **out_effect) {
  if (!source_param || !out_effect) return E_INVALIDARG;
  *out_effect = nullptr;
  ComPtr<fx::IGraphicsEffectSource> source;
  HRESULT hr = source_param->QueryInterface(IID_PPV_ARGS(&source));
  if (FAILED(hr)) return hr;
  ComPtr<fx::IGraphicsEffect> effect;
  hr = build_backdrop_effect(source.Get(), &effect);
  if (FAILED(hr)) return hr;
  ComPtr<IUnknown> unk;
  hr = effect.As(&unk);
  if (FAILED(hr)) return hr;
  *out_effect = unk.Detach();
  return S_OK;
}

extern "C" void mb_win_panel_backdrop_test_set_dtor_cb(void (*cb)(int shutting_down, int had_live)) {
  InterlockedExchangePointer(&g_dtor_cb, reinterpret_cast<void *>(cb));
}

// Exercise the real composition tree on software CI after proving the public entry refuses it.
extern "C" int mb_win_panel_backdrop_set_rect_unchecked(HWND hwnd, int sw, int sh, float x, float y, float w, float h,
                                                        float radius_px) {
  return attach_panel_rect(hwnd, sw, sh, x, y, w, h, radius_px);
}

extern "C" int mb_win_panel_backdrop_set_unchecked(HWND hwnd, int w, int h, float radius_px) {
  return attach_panel_rect(hwnd, w, h, 0.0f, 0.0f, (float)w, (float)h, radius_px);
}
#endif
