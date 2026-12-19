#pragma once
#include <windows.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
int32_t mb_capture_start(HWND owner, HMONITOR monitor, int32_t layer, int32_t fps, int32_t dim, int32_t mips);
int32_t mb_capture_start_ex(int32_t surface_wid, HWND owner, DWORD owner_tid, HMONITOR monitor, int32_t layer,
                            int32_t fps, int32_t dim, int32_t mips);
int32_t mb_capture_wgc_supported(void);
void mb_host_display_capture_stream_stop(int32_t handle);
void mb_capture_window_closed(HWND owner);
void mb_capture_surface_closed(int32_t surface_wid);
void mb_capture_check_owners(void);
void mb_capture_layer_destroyed(int32_t layer);
int mb_capture_streaming(int32_t layer);
#ifdef __cplusplus
}
#endif
