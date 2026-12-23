#pragma once
#include <windows.h>
#ifdef MB_WIN_PANEL_TEST
#include <unknwn.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

// The lower target of a rounded panel. All calls run on the owner thread.
int mb_win_panel_backdrop_supported(void);  // cached per thread
// Forget the cached answer: settings, display, power, composition or the device changed.
void mb_win_panel_backdrop_invalidate_support(void);
#ifdef MB_WIN_PANEL_TEST
int mb_win_panel_backdrop_set_unchecked(HWND hwnd, int w, int h, float radius_px);
int mb_win_panel_backdrop_set_rect_unchecked(HWND hwnd, int sw, int sh, float x, float y, float w, float h,
                                             float radius_px);
// Build the backdrop effect graph (GaussianBlur -> Saturation) around the caller's source parameter.
HRESULT mb_win_panel_backdrop_test_create_effect(IUnknown *source_param, IUnknown **out_effect);
// Called after each thread's panel state is torn down (shutting_down: during process exit).
void mb_win_panel_backdrop_test_set_dtor_cb(void (*cb)(int shutting_down, int had_live));
#endif
int mb_win_panel_backdrop_set(HWND hwnd, int w, int h, float radius_px, int active);
int mb_win_panel_backdrop_set_rect(HWND hwnd, int sw, int sh, float x, float y, float w, float h, float radius_px,
                                   int active);
void mb_win_panel_backdrop_resize(HWND hwnd, int w, int h, float radius_px);
void mb_win_panel_backdrop_resize_rect(HWND hwnd, int sw, int sh, float x, float y, float w, float h,
                                       float radius_px);
int mb_win_panel_backdrop_status(HWND hwnd);  // 1 ready, 0 pending, -1 absent or failed
void mb_win_panel_backdrop_release(HWND hwnd);

#ifdef __cplusplus
}
#endif
