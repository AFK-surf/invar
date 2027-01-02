// Between the app thread, the shell and the clipboard worker.
#pragma once
#include <napi/native_api.h>

void mb_ohos_system_init(napi_env env, napi_value exports);
int mb_ohos_system_ask(const char *what, const char *arg);
void mb_ohos_clip_read(int id);
void mb_ohos_clip_written(int request, int ok);
int mb_ohos_pinch(int kind, int id, double x, double y, int more);
void mb_ohos_pinch_cancel(void);
void mb_ohos_pinch_surface_gone(void);
int32_t mb_host_mods_held(void);
