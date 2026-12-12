// The clip on the upper DirectComposition target covers the canvas and any native views beneath it.
// Its caller commits the change together with the rest of the visual tree.
#pragma once
#include <dcomp.h>

static inline HRESULT mb_win_panel_clip(IDCompositionDevice *device, IDCompositionVisual *root,
                                        IDCompositionRectangleClip **clip, int w, int h, float radius) {
  if (!(radius > 0.0f)) {
    if (!*clip) return S_OK;
    HRESULT hr = root->SetClip((IDCompositionClip *)NULL);
    if (SUCCEEDED(hr)) hr = root->SetBorderMode(DCOMPOSITION_BORDER_MODE_INHERIT);
    (*clip)->Release();
    *clip = NULL;
    return hr;
  }
  if (w <= 0 || h <= 0) return E_INVALIDARG;
  float limit = 0.5f * (float)(w < h ? w : h);
  float r = radius < limit ? radius : limit;
  const float left = 0.0f, top = 0.0f, right = (float)w, bottom = (float)h;
  const DCOMPOSITION_BORDER_MODE mode = DCOMPOSITION_BORDER_MODE_SOFT;
  HRESULT hr = *clip ? S_OK : device->CreateRectangleClip(clip);
  if (SUCCEEDED(hr)) hr = (*clip)->SetLeft(left);
  if (SUCCEEDED(hr)) hr = (*clip)->SetTop(top);
  if (SUCCEEDED(hr)) hr = (*clip)->SetRight(right);
  if (SUCCEEDED(hr)) hr = (*clip)->SetBottom(bottom);
  if (SUCCEEDED(hr)) hr = (*clip)->SetTopLeftRadiusX(r);
  if (SUCCEEDED(hr)) hr = (*clip)->SetTopLeftRadiusY(r);
  if (SUCCEEDED(hr)) hr = (*clip)->SetTopRightRadiusX(r);
  if (SUCCEEDED(hr)) hr = (*clip)->SetTopRightRadiusY(r);
  if (SUCCEEDED(hr)) hr = (*clip)->SetBottomLeftRadiusX(r);
  if (SUCCEEDED(hr)) hr = (*clip)->SetBottomLeftRadiusY(r);
  if (SUCCEEDED(hr)) hr = (*clip)->SetBottomRightRadiusX(r);
  if (SUCCEEDED(hr)) hr = (*clip)->SetBottomRightRadiusY(r);
  if (SUCCEEDED(hr)) hr = root->SetBorderMode(mode);
  if (SUCCEEDED(hr)) hr = root->SetClip(*clip);
#ifdef MB_WIN_PANEL_CLIP_APPLIED
  // DirectComposition has no getters for clip bounds or border mode.
  if (SUCCEEDED(hr)) MB_WIN_PANEL_CLIP_APPLIED(*clip, left, top, right, bottom, r, mode);
#endif
  return hr;
}
