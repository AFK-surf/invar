#pragma once
// Thread-safe one-shot Windows Graphics Capture support check.
// Included by win_display_capture_stream.cpp (production) and win_capture_support_test.cpp (unit test).
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <roapi.h>
#include <wrl.h>
#include <wrl/wrappers/corewrappers.h>
#include <windows.graphics.capture.h>
#include <windows.graphics.capture.interop.h>
#include "win_display_capture_stream.h"

#pragma comment(lib, "user32.lib")

namespace win_capture_support_detail {
namespace wf = ABI::Windows::Foundation;
namespace cap = ABI::Windows::Graphics::Capture;
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Wrappers::HStringReference;

static int64_t wgc_qpc_us(LARGE_INTEGER t0, LARGE_INTEGER t1, LARGE_INTEGER freq) {
  if (freq.QuadPart <= 0) return 0;
  return (int64_t)((t1.QuadPart - t0.QuadPart) * 1000000LL / freq.QuadPart);
}

// Windows stops its capture service the moment the last item made from it is let go, and after a support check with no
// item about. An item asked for just then has the service started again as it stops, which can hang: the caller waits
// 120 s for an error, and every item asked for meanwhile with it. So the newest item is kept until the process ends
// (nothing is captured without a session), and with it an apartment, which must not end with the thread that made the
// item. The newest, not the first: a service that died has taken the items before it along.
static void hold_service(const ComPtr<cap::IGraphicsCaptureItem> &item) {
  static SRWLOCK lock = SRWLOCK_INIT;
  static CO_MTA_USAGE_COOKIE apartment;
  static cap::IGraphicsCaptureItem *held;  // no destructor: the process ending lets go of it
  ComPtr<cap::IGraphicsCaptureItem> last;  // let go of after the lock
  AcquireSRWLockExclusive(&lock);
  if (apartment || SUCCEEDED(CoIncrementMTAUsage(&apartment))) {
    last.Attach(held);
    held = item.Get();
    held->AddRef();
  }
  ReleaseSRWLockExclusive(&lock);
}

static INIT_ONCE wgc_once = INIT_ONCE_STATIC_INIT;
static volatile LONG wgc_cached = -1; // -1 unknown, 0 unsupported, 1 supported; written once, inside wgc_once_fn

#ifdef MB_WGC_TESTING
static volatile LONG wgc_test_runs = 0;
static HANDLE wgc_test_cold_sem = NULL; // released once by every caller that read the cache as unknown
static HANDLE wgc_test_gate_ev = NULL;  // such a caller then waits here before it enters the once
#endif

static BOOL CALLBACK wgc_once_fn(PINIT_ONCE, PVOID param, PVOID *) {
#ifdef MB_WGC_TESTING
  InterlockedIncrement(&wgc_test_runs);
#endif
  MbWgcSupportedTrace *tr = (MbWgcSupportedTrace *)param;
  LARGE_INTEGER freq = {0}, t0 = {0}, t1 = {0}, t2 = {0}, t3 = {0}, t4 = {0}, t5 = {0};
  QueryPerformanceFrequency(&freq);
  MbWgcSupportedTrace local = {};
  local.ran = 1;
  QueryPerformanceCounter(&t0);
  HRESULT hr_ro = RoInitialize(RO_INIT_MULTITHREADED);
  QueryPerformanceCounter(&t1);
  local.ro_init_us = wgc_qpc_us(t0, t1, freq);
  local.ro_init_hr = (uint32_t)hr_ro;
  bool did_ro = SUCCEEDED(hr_ro);
  int32_t ok = 0;
  {
    // Before the check, which would start and stop the service just ahead of the first stream.
    ComPtr<IGraphicsCaptureItemInterop> items;
    ComPtr<cap::IGraphicsCaptureItem> item;
    if (SUCCEEDED(wf::GetActivationFactory(
            HStringReference(RuntimeClass_Windows_Graphics_Capture_GraphicsCaptureItem).Get(), &items)) &&
        SUCCEEDED(items->CreateForMonitor(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY),
                                          IID_PPV_ARGS(&item)))) hold_service(item);
    QueryPerformanceCounter(&t1);
  }
  ComPtr<cap::IGraphicsCaptureSessionStatics> statics;
  HRESULT hr_fac = wf::GetActivationFactory(
      HStringReference(RuntimeClass_Windows_Graphics_Capture_GraphicsCaptureSession).Get(), &statics);
  QueryPerformanceCounter(&t2);
  local.factory_us = wgc_qpc_us(t1, t2, freq);
  local.factory_hr = (uint32_t)hr_fac;
  t3 = t2;
  if (SUCCEEDED(hr_fac) && statics) {
    boolean supported = FALSE;
    HRESULT hr_sup = statics->IsSupported(&supported);
    QueryPerformanceCounter(&t3);
    local.did_is_supported = 1;
    local.is_supported_us = wgc_qpc_us(t2, t3, freq);
    local.is_supported_hr = (uint32_t)hr_sup;
    if (SUCCEEDED(hr_sup) && supported) ok = 1;
  }
  statics.Reset();
  QueryPerformanceCounter(&t4);
  local.release_us = wgc_qpc_us(t3, t4, freq);
  t5 = t4;
  if (did_ro) {
    RoUninitialize();
    QueryPerformanceCounter(&t5);
    local.did_ro_uninit = 1;
    local.ro_uninit_us = wgc_qpc_us(t4, t5, freq);
  }
  if (tr) *tr = local;
  InterlockedExchange(&wgc_cached, ok);
  return TRUE;
}
} // namespace win_capture_support_detail

extern "C" int32_t mb_capture_wgc_supported_traced(MbWgcSupportedTrace *out) {
  using namespace win_capture_support_detail;
  MbWgcSupportedTrace tr = {};
  LONG c = InterlockedCompareExchange(&wgc_cached, -1, -1);
  if (c < 0) {
#ifdef MB_WGC_TESTING
    if (wgc_test_cold_sem) ReleaseSemaphore(wgc_test_cold_sem, 1, NULL);
    if (wgc_test_gate_ev) WaitForSingleObject(wgc_test_gate_ev, INFINITE);
#endif
    // First arriving thread runs the check; concurrent callers wait here without running the callback again.
    InitOnceExecuteOnce(&wgc_once, wgc_once_fn, &tr, NULL);
    // Cache was read as unknown, but another thread ran the check itself (may or may not have blocked).
    if (!tr.ran) tr.waited = 1;
    c = InterlockedCompareExchange(&wgc_cached, -1, -1);
  }
  if (out) *out = tr;
  return c > 0 ? 1 : 0;
}

extern "C" int32_t mb_capture_wgc_supported(void) {
  return mb_capture_wgc_supported_traced(NULL);
}
