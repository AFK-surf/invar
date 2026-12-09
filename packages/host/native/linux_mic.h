// Linux live microphone amplitude & multi-band capture via runtime-loaded libpulse-simple.so.0
// (zero build-time libpulse dev dependency; degrades gracefully to UNAVAILABLE when absent).
// Every capture session runs on a detached worker thread owning its own LinuxMicSession so
// start/stop on the render thread are non-blocking O(1) operations (zero pthread_join on UI thread).
// Included from linux_stream.c.
#pragma once

#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>

#include "mic_dsp.h"

// ABI-stable PulseAudio simple API definitions (pulse/sample.h, pulse/def.h, pulse/simple.h).
typedef struct mb_pa_sample_spec {
  int format;
  uint32_t rate;
  uint8_t channels;
} mb_pa_sample_spec;

typedef struct mb_pa_buffer_attr {
  uint32_t maxlength;
  uint32_t tlength;
  uint32_t prebuf;
  uint32_t minreq;
  uint32_t fragsize;
} mb_pa_buffer_attr;

enum {
  MB_PA_SAMPLE_FLOAT32LE = 5,
  MB_PA_STREAM_RECORD = 2,
};

typedef void *(*mb_pa_simple_new_fn)(
    const char *server,
    const char *name,
    int dir,
    const char *dev,
    const char *stream_name,
    const mb_pa_sample_spec *ss,
    const void *map,
    const mb_pa_buffer_attr *attr,
    int *error);
typedef int (*mb_pa_simple_read_fn)(void *s, void *data, size_t bytes, int *error);
typedef void (*mb_pa_simple_free_fn)(void *s);

typedef struct MBLinuxPulse {
  int loaded;
  void *handle;
  mb_pa_simple_new_fn simple_new;
  mb_pa_simple_read_fn simple_read;
  mb_pa_simple_free_fn simple_free;
} MBLinuxPulse;

typedef struct LinuxMicSession {
  uint64_t gen;
  atomic_int stop_req;
} LinuxMicSession;

static MBLinuxPulse g_pa;
static GMutex g_mic_lock;
static MBMicDSP g_mic_dsp;
static LinuxMicSession *g_mic_sess = NULL;
static uint64_t g_mic_gen = 0;

static int mb_linux_pulse_load(void) {
  static gsize once = 0;
  if (g_once_init_enter(&once)) {
    g_pa.loaded = 1;
    void *h = dlopen("libpulse-simple.so.0", RTLD_NOW | RTLD_LOCAL);
    if (h) {
      void *s_new = dlsym(h, "pa_simple_new");
      void *s_read = dlsym(h, "pa_simple_read");
      void *s_free = dlsym(h, "pa_simple_free");
      if (s_new && s_read && s_free) {
        memcpy(&g_pa.simple_new, &s_new, sizeof(void *));
        memcpy(&g_pa.simple_read, &s_read, sizeof(void *));
        memcpy(&g_pa.simple_free, &s_free, sizeof(void *));
        g_pa.handle = h;
      } else {
        dlclose(h);
      }
    }
    g_once_init_leave(&once, 1);
  }
  return g_pa.handle != NULL;
}

static void *mb_linux_mic_worker(void *arg) {
  LinuxMicSession *sess = (LinuxMicSession *)arg;
  uint64_t gen = sess->gen;

  if (atomic_load(&sess->stop_req)) goto done;

  if (!mb_linux_pulse_load()) {
    g_mutex_lock(&g_mic_lock);
    if (gen == g_mic_gen && !atomic_load(&sess->stop_req)) {
      mb_mic_dsp_set_state(&g_mic_dsp, MB_MIC_STATE_UNAVAILABLE);
    }
    g_mutex_unlock(&g_mic_lock);
    mb_app_wake();
    goto done;
  }

  mb_pa_sample_spec ss;
  ss.format = MB_PA_SAMPLE_FLOAT32LE;
  ss.rate = 48000;
  ss.channels = 1;

  mb_pa_buffer_attr attr;
  attr.maxlength = (uint32_t)-1;
  attr.tlength = (uint32_t)-1;
  attr.prebuf = (uint32_t)-1;
  attr.minreq = (uint32_t)-1;
  attr.fragsize = (uint32_t)(512 * sizeof(float));

  int pa_err = 0;
  void *pa = g_pa.simple_new(NULL, "invar", MB_PA_STREAM_RECORD, NULL, "microphone", &ss, NULL, &attr, &pa_err);
  if (!pa) {
    g_mutex_lock(&g_mic_lock);
    if (gen == g_mic_gen && !atomic_load(&sess->stop_req)) {
      mb_mic_dsp_set_state(&g_mic_dsp, MB_MIC_STATE_UNAVAILABLE);
    }
    g_mutex_unlock(&g_mic_lock);
    mb_app_wake();
    goto done;
  }

  if (atomic_load(&sess->stop_req)) {
    g_pa.simple_free(pa);
    goto done;
  }

  g_mutex_lock(&g_mic_lock);
  if (gen == g_mic_gen && !atomic_load(&sess->stop_req)) {
    mb_mic_dsp_set_state(&g_mic_dsp, MB_MIC_STATE_ACTIVE);
  }
  g_mutex_unlock(&g_mic_lock);
  mb_app_wake();

  float buf[512];
  while (!atomic_load(&sess->stop_req)) {
    int err = 0;
    if (g_pa.simple_read(pa, buf, sizeof(buf), &err) < 0) {
      g_mutex_lock(&g_mic_lock);
      if (gen == g_mic_gen && !atomic_load(&sess->stop_req)) {
        mb_mic_dsp_set_state(&g_mic_dsp, MB_MIC_STATE_ERROR);
      }
      g_mutex_unlock(&g_mic_lock);
      mb_app_wake();
      break;
    }
    if (atomic_load(&sess->stop_req)) break;
    double now = mb_now_ms();
    int woke = 0;
    g_mutex_lock(&g_mic_lock);
    if (gen == g_mic_gen && g_mic_dsp.state == MB_MIC_STATE_ACTIVE) {
      woke = mb_mic_dsp_push_f32(&g_mic_dsp, buf, 512, 1, 48000.0, now);
    }
    g_mutex_unlock(&g_mic_lock);
    if (woke) mb_app_wake();
  }

  g_pa.simple_free(pa);

done:
  g_mutex_lock(&g_mic_lock);
  if (g_mic_sess == sess) g_mic_sess = NULL;
  g_mutex_unlock(&g_mic_lock);
  free(sess);
  return NULL;
}

static void mb_linux_mic_signal_stop_locked(void) {
  if (g_mic_sess) {
    atomic_store(&g_mic_sess->stop_req, 1);
    g_mic_sess = NULL;
  }
}

int32_t mb_host_mic_start(int32_t bands) {
  int32_t nb = mb_mic_clamp_bands(bands);
  LinuxMicSession *sess = (LinuxMicSession *)calloc(1, sizeof(LinuxMicSession));
  if (!sess) return 0;

  g_mutex_lock(&g_mic_lock);
  mb_linux_mic_signal_stop_locked();
  g_mic_gen += 1;
  sess->gen = g_mic_gen;
  atomic_store(&sess->stop_req, 0);
  mb_mic_dsp_init(&g_mic_dsp, nb, 48000.0);
  mb_mic_dsp_set_state(&g_mic_dsp, MB_MIC_STATE_STARTING);
  pthread_t th;
  int rc = pthread_create(&th, NULL, mb_linux_mic_worker, sess);
  if (rc == 0) {
    g_mic_sess = sess;
    pthread_detach(th);  // Worker owns sess and frees it on exit; zero render-thread join.
  } else {
    mb_mic_dsp_set_state(&g_mic_dsp, MB_MIC_STATE_ERROR);
  }
  g_mutex_unlock(&g_mic_lock);
  if (rc != 0) free(sess);
  mb_app_wake();
  return rc == 0 ? 1 : 0;
}

void mb_host_mic_stop(void) {
  g_mutex_lock(&g_mic_lock);
  mb_linux_mic_signal_stop_locked();
  g_mic_gen += 1;
  mb_mic_dsp_set_state(&g_mic_dsp, MB_MIC_STATE_IDLE);
  g_mic_dsp.wake_pending = 0;
  g_mutex_unlock(&g_mic_lock);
}

int32_t mb_host_mic_poll(double *out, int32_t max_len) {
  g_mutex_lock(&g_mic_lock);
  int32_t n = mb_mic_dsp_read(&g_mic_dsp, out, max_len);
  g_mutex_unlock(&g_mic_lock);
  return n;
}

int32_t mb_host_mic_read_pcm(uint8_t *out, int32_t max_len) {
  g_mutex_lock(&g_mic_lock);
  int32_t n = mb_mic_dsp_read_pcm16(&g_mic_dsp, out, max_len);
  g_mutex_unlock(&g_mic_lock);
  return n;
}

void mb_mic_tell(mb_outside_fn f) {
  int32_t st = 0, seq = 0;
  g_mutex_lock(&g_mic_lock);
  int has = mb_mic_dsp_take_notify(&g_mic_dsp, &st, &seq);
  g_mutex_unlock(&g_mic_lock);
  if (has && f) f(MB_OUTSIDE_MIC, st, seq);
}
