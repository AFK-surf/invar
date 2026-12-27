// Shared by the HarmonyOS host's own files (ohos_app.c, ohos_text.c, ohos_image.c); what they share with the renderer
// and its keepers of glyphs and images (linux_render.c, built here too) is in linux.h.
#pragma once
#include <hilog/log.h>
#include <stddef.h>
#include <stdint.h>
#include "moonbit.h"

#define LOG(...) OH_LOG_Print(LOG_APP, LOG_INFO, 0x1A7A, "invar", __VA_ARGS__)

// UTF-16 as malloc'd UTF-8 (a lone surrogate or a NUL as U+FFFD); NULL where there is no memory for it
char *mb_ohos_utf8(const uint16_t *u, int32_t len);
char *mb_ohos_utf8_of(moonbit_string_t s);
// a file's bytes, malloc'd; NULL where it cannot be read
uint8_t *mb_ohos_read_file(const char *path, size_t *len);
void mb_host_request_frame(void);
// (linux_render.c) the directory the GL programs made are kept in, taken from there as the app starts again
void mb_render_programs_kept_in(const char *dir);
