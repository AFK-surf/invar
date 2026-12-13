// Monotonic wall-clock timer (ms), peak RSS (KB), and platform GPU renderer tag for bench_gpu.

#include <stdint.h>
#include <sys/resource.h>
#include <time.h>
#include "linux_vmhwm.h"
#include "mbfb_replay.h"

#if defined(__APPLE__)
#include <mach/mach.h>
#endif

double invar_bench_gpu_now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec * 1.0e-6;
}

int64_t invar_bench_gpu_rss_kb(void) {
#if defined(__linux__)
  int64_t hwm_kb = invar_read_linux_vmhwm_kb();
  if (hwm_kb > 0) {
    return hwm_kb;
  }
#endif
  int64_t peak_kb = 0;
  struct rusage ru;
  if (getrusage(RUSAGE_SELF, &ru) == 0) {
#if defined(__APPLE__)
    peak_kb = (int64_t)(ru.ru_maxrss / 1024);
#else
    peak_kb = (int64_t)ru.ru_maxrss;
#endif
  }
#if defined(__APPLE__)
  mach_task_basic_info_data_t info;
  mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
  if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&info, &count) == KERN_SUCCESS) {
    int64_t cur_kb = (int64_t)(info.resident_size / 1024);
    if (cur_kb > peak_kb) {
      peak_kb = cur_kb;
    }
  }
#endif
  return peak_kb;
}

extern void mb_render_draw_timed(const float *inst, int32_t count, double r, double g, double b, double *out);

void invar_bench_gpu_draw_timed(const float *inst, int32_t count, double r, double g, double b, double *out) {
  mb_render_draw_timed(inst, count, r, g, b, out);
}

// ---- --replay: an MBFB1 stream (mbfb_replay.h) drawn offscreen frame by frame ----

extern int mb_render_init_offscreen(double w, double h, double scale);
extern void mb_host_set_dark(int32_t dark);
extern void mb_host_render_dirty(double x, double y, double w, double h);
extern void mb_render_gpu_diag_enable(int32_t every);
extern int32_t mb_render_gpu_diag_take(double *out, int32_t cap);

static MbfbStream replay_stream;

// Loads the stream at `path` (its images' ids put to none where `zero_textures`): MBFB_OK and `hdr` (7: w, h, scale,
// dark, frame_count, the image ids put to none, the group headers left in it: said on stderr too), or the error, said
// on stderr.
int32_t invar_bench_gpu_replay_open(const char *path, int64_t path_len, int32_t zero_textures, double *hdr) {
  mbfb_free(&replay_stream);
  if (path_len < 0) path_len = 0;
  int err = mbfb_load(path, (size_t)path_len, &replay_stream);
  if (err != MBFB_OK) {
    fprintf(stderr, "invar-bench-gpu: --replay %.*s: %s\n", (int)path_len, path, mbfb_error_name(err));
    return err;
  }
  uint64_t zeroed = zero_textures ? mbfb_zero_textures(&replay_stream) : 0;
  hdr[0] = replay_stream.w;
  hdr[1] = replay_stream.h;
  hdr[2] = replay_stream.scale;
  hdr[3] = (replay_stream.flags & MBFB_FLAG_DARK) ? 1.0 : 0.0;
  hdr[4] = replay_stream.frame_count;
  hdr[5] = (double)zeroed;
  uint64_t heads = mbfb_unresolved_group_headers(&replay_stream);
  hdr[6] = (double)heads;
  if (heads > 0)
    fprintf(stderr,
            "invar-bench-gpu: --replay %.*s: warning: %llu group headers (kind 13) not drawn out: the stream holds none of "
            "their groups' instances, so the replay draws less than the host did; record it with the headers drawn "
            "out (damage::Groups::draw_out) first\n",
            (int)path_len, path, (unsigned long long)heads);
  return MBFB_OK;
}

static void replay_frame(const MbfbFrame *f, double *timing) {
  if (f->dirty_whole || f->dirty_n == 0) {
    mb_host_render_dirty(0, 0, -1, -1);
  } else {
    for (uint32_t k = 0; k < f->dirty_n; k++)
      mb_host_render_dirty(f->dirty[k * 4], f->dirty[k * 4 + 1], f->dirty[k * 4 + 2], f->dirty[k * 4 + 3]);
  }
  static const float none[MBFB_INST_FLOATS] = {0};
  mb_render_draw_timed(f->inst ? f->inst : none, (int32_t)f->inst_count, f->clear[0], f->clear[1], f->clear[2],
                       timing);
}

// Draws the loaded stream offscreen: `warmup` passes untimed, then the diagnostics begun and `loops` passes, each
// frame's CPU and GPU ms into cpu[] and gpu[] (loops * frame_count each), the diagnostics taken into diag (32). How many
// frames were timed, or -1 where there is no offscreen renderer.
int32_t invar_bench_gpu_replay_run(int32_t warmup, int32_t loops, double *cpu, double *gpu, double *diag) {
  if (!replay_stream.frames) return -1;
  if (!mb_render_init_offscreen(replay_stream.w, replay_stream.h, replay_stream.scale)) return -1;
  mb_host_set_dark((replay_stream.flags & MBFB_FLAG_DARK) ? 1 : 0);
  double t[2];
  for (int32_t l = 0; l < warmup; l++)
    for (uint32_t i = 0; i < replay_stream.frame_count; i++) replay_frame(&replay_stream.frames[i], t);
  mb_render_gpu_diag_enable(1);
  int32_t n = 0;
  for (int32_t l = 0; l < loops; l++) {
    for (uint32_t i = 0; i < replay_stream.frame_count; i++) {
      t[0] = 0.0;
      t[1] = -1.0;
      replay_frame(&replay_stream.frames[i], t);
      cpu[n] = t[0];
      gpu[n] = t[1];
      n++;
    }
  }
  mb_render_gpu_diag_take(diag, 32);
  return n;
}

void invar_bench_gpu_replay_close(void) { mbfb_free(&replay_stream); }

int32_t invar_bench_gpu_platform_id(void) {
#if defined(__APPLE__)
  return 1; // Apple Metal
#elif defined(__linux__)
  return 2; // EGL/GLES3
#else
  return 0;
#endif
}
