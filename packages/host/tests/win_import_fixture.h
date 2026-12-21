// Shared D3D11 keyed-mutex texture producer fixture for Windows layer-import tests.
// Implemented in C++ with RAII COM wrappers; exposes a minimal C ABI for both
// native renderer tests and the C embedded host smoke runner.
#ifndef INVAR_WIN_IMPORT_FIXTURE_H
#define INVAR_WIN_IMPORT_FIXTURE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MbWinImportProducer MbWinImportProducer;
typedef struct MbWinImportTex MbWinImportTex;

// Creates a separate D3D11 producer device aligned to the DXGI adapter of
// `invar_d3d11_device` (ID3D11Device *). Falls back to WARP if NULL.
MbWinImportProducer *mb_win_import_producer_create(void *invar_d3d11_device);
void mb_win_import_producer_destroy(MbWinImportProducer *p);

// Creates a valid shared BGRA8_UNORM 2D texture (1 mip, 1 array slice, 1 sample)
// with SHARED_NTHANDLE | SHARED_KEYEDMUTEX and an NT handle.
MbWinImportTex *mb_win_import_tex_create(MbWinImportProducer *p, int w, int h);

// Creates a shared NT-handle 2D texture with custom DXGI_FORMAT, mip count, array
// size, sample count, and optional keyed mutex (for negative descriptor tests).
MbWinImportTex *mb_win_import_tex_create_custom(MbWinImportProducer *p,
                                                int w,
                                                int h,
                                                uint32_t dxgi_format,
                                                int mip_levels,
                                                int array_size,
                                                int sample_count,
                                                int keyed_mutex);

void mb_win_import_tex_destroy(MbWinImportTex *t);
void *mb_win_import_tex_handle(MbWinImportTex *t);

// Writes premultiplied RGBA8 pixels (converted to BGRA8) under keyed mutex key 0,
// then releases key 0 and flushes the producer context. Returns 1 on success.
int mb_win_import_tex_write_rgba(MbWinImportProducer *p,
                                 MbWinImportTex *t,
                                 const uint8_t *rgba,
                                 int byte_len);

// Fills the texture with a solid premultiplied RGBA8 color under key 0 + Flush.
int mb_win_import_tex_fill_rgba(MbWinImportProducer *p,
                                MbWinImportTex *t,
                                uint8_t r,
                                uint8_t g,
                                uint8_t b,
                                uint8_t a);

// Explicitly acquires / releases keyed mutex key 0 (for contention tests).
int mb_win_import_tex_lock(MbWinImportTex *t);
int mb_win_import_tex_unlock(MbWinImportProducer *p, MbWinImportTex *t);

// Verifies that `invar_d3d11_device` can open `nt_handle` via ID3D11Device1::OpenSharedResource1.
int mb_win_import_can_open_shared(void *invar_d3d11_device, void *nt_handle);

#ifdef __cplusplus
}
#endif

#endif
