// C++ implementation of the shared D3D11 keyed-mutex producer fixture.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <new>

#include "win_import_fixture.h"

namespace {

template <typename T>
class ComHolder {
 public:
  ComHolder() : ptr_(NULL) {}
  ~ComHolder() { reset(); }
  ComHolder(const ComHolder &) = delete;
  ComHolder &operator=(const ComHolder &) = delete;

  void reset(T *p = NULL) {
    if (ptr_) ptr_->Release();
    ptr_ = p;
  }
  T *get() const { return ptr_; }
  T **put() {
    reset();
    return &ptr_;
  }
  T *operator->() const { return ptr_; }
  explicit operator bool() const { return ptr_ != NULL; }

 private:
  T *ptr_;
};

class HandleHolder {
 public:
  HandleHolder() : h_(NULL) {}
  ~HandleHolder() { reset(); }
  HandleHolder(const HandleHolder &) = delete;
  HandleHolder &operator=(const HandleHolder &) = delete;

  void reset(HANDLE h = NULL) {
    if (h_ && h_ != INVALID_HANDLE_VALUE) CloseHandle(h_);
    h_ = h;
  }
  HANDLE get() const { return h_; }
  HANDLE *put() {
    reset();
    return &h_;
  }

 private:
  HANDLE h_;
};

}  // namespace

struct MbWinImportProducer {
  ComHolder<ID3D11Device> dev;
  ComHolder<ID3D11DeviceContext> ctx;
};

struct MbWinImportTex {
  ComHolder<ID3D11Texture2D> tex;
  ComHolder<IDXGIKeyedMutex> mutex;
  HandleHolder nt_handle;
  int w;
  int h;
};

extern "C" MbWinImportProducer *mb_win_import_producer_create(void *invar_d3d11_device) {
  ComHolder<IDXGIAdapter> adapter;
  if (invar_d3d11_device) {
    ID3D11Device *src_dev = static_cast<ID3D11Device *>(invar_d3d11_device);
    ComHolder<IDXGIDevice> dxgi_dev;
    if (FAILED(src_dev->QueryInterface(__uuidof(IDXGIDevice),
                                       reinterpret_cast<void **>(dxgi_dev.put()))) ||
        !dxgi_dev || FAILED(dxgi_dev->GetAdapter(adapter.put())) || !adapter) {
      return NULL;
    }
  }

  MbWinImportProducer *p = new (std::nothrow) MbWinImportProducer();
  if (!p) return NULL;

  const D3D_FEATURE_LEVEL levels[] = {
      D3D_FEATURE_LEVEL_11_1,
      D3D_FEATURE_LEVEL_11_0,
      D3D_FEATURE_LEVEL_10_1,
      D3D_FEATURE_LEVEL_10_0,
  };
  UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
  HRESULT hr = E_FAIL;
  if (adapter) {
    hr = D3D11CreateDevice(adapter.get(), D3D_DRIVER_TYPE_UNKNOWN, NULL, flags, levels,
                           (UINT)(sizeof(levels) / sizeof(levels[0])), D3D11_SDK_VERSION,
                           p->dev.put(), NULL, p->ctx.put());
  } else {
    hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, flags, levels,
                           (UINT)(sizeof(levels) / sizeof(levels[0])), D3D11_SDK_VERSION,
                           p->dev.put(), NULL, p->ctx.put());
    if (FAILED(hr) || !p->dev || !p->ctx) {
      p->dev.reset();
      p->ctx.reset();
      hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, flags, levels,
                             (UINT)(sizeof(levels) / sizeof(levels[0])), D3D11_SDK_VERSION,
                             p->dev.put(), NULL, p->ctx.put());
    }
  }
  if (FAILED(hr) || !p->dev || !p->ctx) {
    delete p;
    return NULL;
  }
  return p;
}

extern "C" void mb_win_import_producer_destroy(MbWinImportProducer *p) {
  delete p;
}

extern "C" MbWinImportTex *mb_win_import_tex_create_custom(MbWinImportProducer *p,
                                                           int w,
                                                           int h,
                                                           uint32_t dxgi_format,
                                                           int mip_levels,
                                                           int array_size,
                                                           int sample_count,
                                                           int keyed_mutex) {
  if (!p || !p->dev || w <= 0 || h <= 0 || mip_levels <= 0 || array_size <= 0 || sample_count <= 0) {
    return NULL;
  }
  MbWinImportTex *t = new (std::nothrow) MbWinImportTex();
  if (!t) return NULL;
  t->w = w;
  t->h = h;

  D3D11_TEXTURE2D_DESC td = {};
  td.Width = (UINT)w;
  td.Height = (UINT)h;
  td.MipLevels = (UINT)mip_levels;
  td.ArraySize = (UINT)array_size;
  td.Format = static_cast<DXGI_FORMAT>(dxgi_format);
  td.SampleDesc.Count = (UINT)sample_count;
  td.SampleDesc.Quality = 0;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
  td.CPUAccessFlags = 0;
  td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE |
                 (keyed_mutex ? D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX : 0);

  if (FAILED(p->dev->CreateTexture2D(&td, NULL, t->tex.put())) || !t->tex) {
    delete t;
    return NULL;
  }

  if (keyed_mutex) {
    if (FAILED(t->tex->QueryInterface(__uuidof(IDXGIKeyedMutex),
                                      reinterpret_cast<void **>(t->mutex.put()))) ||
        !t->mutex) {
      delete t;
      return NULL;
    }
  }

  ComHolder<IDXGIResource1> res1;
  if (FAILED(t->tex->QueryInterface(__uuidof(IDXGIResource1),
                                    reinterpret_cast<void **>(res1.put()))) ||
      !res1) {
    delete t;
    return NULL;
  }

  DWORD access = DXGI_SHARED_RESOURCE_READ | (keyed_mutex ? DXGI_SHARED_RESOURCE_WRITE : 0);
  if (FAILED(res1->CreateSharedHandle(NULL, access, NULL, t->nt_handle.put())) || !t->nt_handle.get()) {
    delete t;
    return NULL;
  }
  return t;
}

extern "C" MbWinImportTex *mb_win_import_tex_create(MbWinImportProducer *p, int w, int h) {
  return mb_win_import_tex_create_custom(p, w, h, (uint32_t)DXGI_FORMAT_B8G8R8A8_UNORM, 1, 1, 1, 1);
}

extern "C" void mb_win_import_tex_destroy(MbWinImportTex *t) {
  delete t;
}

extern "C" void *mb_win_import_tex_handle(MbWinImportTex *t) {
  return t ? (void *)t->nt_handle.get() : NULL;
}

extern "C" int mb_win_import_tex_write_rgba(MbWinImportProducer *p,
                                            MbWinImportTex *t,
                                            const uint8_t *rgba,
                                            int byte_len) {
  if (!p || !p->ctx || !t || !t->tex || !t->mutex || !rgba) return 0;
  int need = t->w * t->h * 4;
  if (byte_len != need) return 0;

  uint8_t *bgra = static_cast<uint8_t *>(malloc((size_t)need));
  if (!bgra) return 0;
  for (int i = 0; i < need; i += 4) {
    bgra[i + 0] = rgba[i + 2];
    bgra[i + 1] = rgba[i + 1];
    bgra[i + 2] = rgba[i + 0];
    bgra[i + 3] = rgba[i + 3];
  }

  HRESULT hr = t->mutex->AcquireSync(0, 5000);
  if (hr != S_OK) {
    free(bgra);
    return 0;
  }
  p->ctx->UpdateSubresource(t->tex.get(), 0, NULL, bgra, (UINT)(t->w * 4), 0);
  HRESULT hr_rel = t->mutex->ReleaseSync(0);
  p->ctx->Flush();
  free(bgra);
  return hr_rel == S_OK ? 1 : 0;
}

extern "C" int mb_win_import_tex_fill_rgba(MbWinImportProducer *p,
                                           MbWinImportTex *t,
                                           uint8_t r,
                                           uint8_t g,
                                           uint8_t b,
                                           uint8_t a) {
  if (!t || t->w <= 0 || t->h <= 0) return 0;
  int need = t->w * t->h * 4;
  uint8_t *rgba = static_cast<uint8_t *>(malloc((size_t)need));
  if (!rgba) return 0;
  for (int i = 0; i < need; i += 4) {
    rgba[i + 0] = r;
    rgba[i + 1] = g;
    rgba[i + 2] = b;
    rgba[i + 3] = a;
  }
  int ok = mb_win_import_tex_write_rgba(p, t, rgba, need);
  free(rgba);
  return ok;
}

extern "C" int mb_win_import_tex_lock(MbWinImportTex *t) {
  if (!t || !t->mutex) return 0;
  return t->mutex->AcquireSync(0, 5000) == S_OK ? 1 : 0;
}

extern "C" int mb_win_import_tex_unlock(MbWinImportProducer *p, MbWinImportTex *t) {
  if (!p || !p->ctx || !t || !t->mutex) return 0;
  HRESULT hr = t->mutex->ReleaseSync(0);
  p->ctx->Flush();
  return hr == S_OK ? 1 : 0;
}

extern "C" int mb_win_import_can_open_shared(void *invar_d3d11_device, void *nt_handle) {
  if (!invar_d3d11_device || !nt_handle) return 0;
  ID3D11Device *dev = static_cast<ID3D11Device *>(invar_d3d11_device);
  ComHolder<ID3D11Device1> dev1;
  if (FAILED(dev->QueryInterface(__uuidof(ID3D11Device1), reinterpret_cast<void **>(dev1.put()))) ||
      !dev1) {
    return 0;
  }
  ComHolder<ID3D11Texture2D> tex;
  HRESULT hr = dev1->OpenSharedResource1(static_cast<HANDLE>(nt_handle), __uuidof(ID3D11Texture2D),
                                         reinterpret_cast<void **>(tex.put()));
  return (SUCCEEDED(hr) && tex) ? 1 : 0;
}
