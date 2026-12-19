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
int32_t mb_capture_wgc_cached(void);
typedef struct MbWgcSupportedOpts {
  int32_t force_log;
  int32_t test_delay_ms;
  int32_t test_force_unsupported;
} MbWgcSupportedOpts;
typedef struct MbWgcSupportedTrace {
  int32_t ran;
  int32_t did_is_supported;
  int32_t did_ro_uninit;
  int64_t ro_init_us;
  int64_t factory_us;
  int64_t is_supported_us;
  int64_t release_us;
  int64_t ro_uninit_us;
  uint32_t ro_init_hr;
  uint32_t factory_hr;
  uint32_t is_supported_hr;
} MbWgcSupportedTrace;
int32_t mb_capture_wgc_supported_traced(const MbWgcSupportedOpts *opts, MbWgcSupportedTrace *out);
void mb_host_display_capture_stream_stop(int32_t handle);
void mb_capture_window_closed(HWND owner);
void mb_capture_surface_closed(int32_t surface_wid);
void mb_capture_check_owners(void);
void mb_capture_layer_destroyed(int32_t layer);
int mb_capture_streaming(int32_t layer);
#ifdef __cplusplus
}
#endif
