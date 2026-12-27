// Shared C prototypes for packages/film/native/film_bridge.c (matching packages/film/src/film_native.pion).
#ifndef INVAR_FILM_BRIDGE_H
#define INVAR_FILM_BRIDGE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

int32_t pion_film_supported(void);
void pion_film_set_view(double w, double h, double scale);
void pion_film_dirty(double x, double y, double w, double h);
double pion_film_now_ms(void);
void pion_film_spin(double ms);
int32_t pion_film_open(const char *path, int64_t path_len, int32_t w, int32_t h, int32_t fps);
int32_t pion_film_draw(const float *inst, int32_t count, double r, double g, double b);
int32_t pion_film_put(int32_t k);
int32_t pion_film_close(int32_t frames);
int32_t pion_film_cancel(void);
int32_t pion_film_finish(int32_t publish);
int32_t pion_film_snapshot(const char *path, int64_t path_len, int32_t transparent);
int32_t pion_film_snapshot_drawn(const char *path, int64_t path_len);
int32_t pion_film_snapshot_inst(const float *inst, int32_t count, double r, double g, double b,
                                int32_t transparent, int32_t async_write, const char *path, int64_t path_len);
int32_t pion_film_read_rgba_inst(const float *inst, int32_t count, double r, double g, double b,
                                 int32_t transparent, uint8_t *out, int32_t out_len);
int32_t pion_film_flush_snapshots(void);
int32_t pion_film_png_pair(const uint8_t *bgra, int32_t w, int32_t h, const char *fast_path, int64_t fast_len,
                           const char *ref_path, int64_t ref_len);
int32_t pion_film_snapshot_reference(const char *path, int64_t path_len, int32_t transparent);
int32_t pion_film_png_verify_strict(const char *path, int64_t path_len);
void pion_film_say(const char *msg, int64_t msg_len);
int64_t pion_film_file_size(const char *path, int64_t path_len);
int64_t pion_film_read_file(const char *path, int64_t path_len, uint8_t *out, int64_t cap);
int32_t pion_film_write_file(const char *path, int64_t path_len, const uint8_t *data, int64_t data_len);
int32_t pion_film_pid(void);
int32_t pion_film_remove_file(const char *path, int64_t path_len);
int32_t pion_film_ensure_parent_dir(const char *path, int64_t path_len);
int64_t pion_film_run_dir(char *out, int64_t cap);

#ifdef __cplusplus
}
#endif

#endif
