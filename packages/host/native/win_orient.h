// A picture's EXIF orientation as WIC reads it (win_image.cpp, and the remote host's decoder: remote_win.cpp).
#ifndef WIN_ORIENT_H
#define WIN_ORIENT_H

#include <windows.h>
#include <wincodec.h>

static UINT16 orientation(IWICBitmapFrameDecode *frame) {
  IWICMetadataQueryReader *q = NULL;
  UINT16 o = 1;
  if (FAILED(frame->GetMetadataQueryReader(&q))) return 1;
  // the policy name covers JPEG, TIFF and HEIF; the path, JPEG without it
  const wchar_t *names[] = {L"System.Photo.Orientation", L"/app1/ifd/{ushort=274}"};
  for (const wchar_t *n : names) {
    PROPVARIANT v;
    PropVariantInit(&v);
    HRESULT hr = q->GetMetadataByName(n, &v);
    if (SUCCEEDED(hr) && v.vt == VT_UI2) o = v.uiVal;
    PropVariantClear(&v);
    if (SUCCEEDED(hr)) break;
  }
  q->Release();
  return o >= 1 && o <= 8 ? o : 1;
}

// EXIF orientation to what turns the stored picture upright (WIC flips
// before it rotates)
static WICBitmapTransformOptions upright(UINT16 o) {
  switch (o) {
    case 2: return WICBitmapTransformFlipHorizontal;
    case 3: return WICBitmapTransformRotate180;
    case 4: return WICBitmapTransformFlipVertical;
    case 5: return (WICBitmapTransformOptions)(WICBitmapTransformRotate270 | WICBitmapTransformFlipHorizontal);
    case 6: return WICBitmapTransformRotate90;
    case 7: return (WICBitmapTransformOptions)(WICBitmapTransformRotate90 | WICBitmapTransformFlipHorizontal);
    case 8: return WICBitmapTransformRotate270;
    default: return WICBitmapTransformRotate0;
  }
}

#endif
