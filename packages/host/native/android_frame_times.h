#ifndef MB_ANDROID_FRAME_TIMES_H
#define MB_ANDROID_FRAME_TIMES_H

// What the system says of the frames a surface showed (EGL_ANDROID_get_frame_timestamps): when the GPU finished one,
// when the compositor latched it, composited it, and when the display showed it (CLOCK_MONOTONIC's ns, as
// System.nanoTime's; -1 none, -2 not yet). EGL's calls are pointers: android_host.c looks them up,
// android_frame_times_test.c plays the system. The GL thread's alone, its surface current.
enum { MB_FRAME_TIMES = 4 };
static const int mb_frame_time_names[MB_FRAME_TIMES] = {
    0x3435,  // EGL_RENDERING_COMPLETE_TIME_ANDROID
    0x3436,  // EGL_COMPOSITION_LATCH_TIME_ANDROID
    0x3437,  // EGL_FIRST_COMPOSITION_START_TIME_ANDROID
    0x343A,  // EGL_DISPLAY_PRESENT_TIME_ANDROID
};

typedef struct {
  void *(*display)(void);
  void *(*surface)(int readdraw);
  unsigned (*attrib)(void *dpy, void *surface, int name, int value);
  unsigned (*query)(void *dpy, void *surface, int name, int *value);
  unsigned (*next_id)(void *dpy, void *surface, unsigned long long *id);
  unsigned (*times)(void *dpy, void *surface, unsigned long long id, int n, const int *names, long long *values);
  unsigned (*supported)(void *dpy, void *surface, int name);
  // Which of the times above the surface can say, by their place there (`n`: -1 not asked yet). A display whose shown
  // time cannot be trusted does not say it, and one such name makes the call fail for all four.
  int can[MB_FRAME_TIMES], n;
} MBFrameTimes;

// The id of the frame the next swap presents, the surface keeping its frames' times from now on; -4 where it keeps
// none, -5 where the system gave no id.
static inline long long mb_frame_times_next(MBFrameTimes *f) {
  void *d = f->display(), *s = f->surface(0x3059 /* EGL_DRAW */);
  // (EGL_TIMESTAMPS_ANDROID: kept for the surface's frames from now on. Asked of the surface itself each time, never
  // remembered by its address: one made anew as the app comes back may have the address of the one gone, and would be
  // left untimed)
  int kept = 0;
  if (!f->query(d, s, 0x3430, &kept)) kept = 0;
  if (!kept && !f->attrib(d, s, 0x3430, 1)) return -4;
  if (!kept || f->n < 0) {
    f->n = 0;
    for (int k = 0; k < MB_FRAME_TIMES; k++) {
      if (f->supported(d, s, mb_frame_time_names[k])) f->can[f->n++] = k;
    }
  }
  if (!f->n) return -4;
  unsigned long long id;
  return f->next_id(d, s, &id) ? (long long)id : -5;
}

// The four times of frame `id` into `out`, -1 those the surface cannot say; 0: none said (no longer kept).
static inline int mb_frame_times_read(const MBFrameTimes *f, unsigned long long id, long long out[MB_FRAME_TIMES]) {
  int names[MB_FRAME_TIMES];
  long long said[MB_FRAME_TIMES];
  if (f->n <= 0) return 0;
  for (int k = 0; k < f->n; k++) names[k] = mb_frame_time_names[f->can[k]];
  if (!f->times(f->display(), f->surface(0x3059), id, f->n, names, said)) return 0;
  for (int k = 0; k < MB_FRAME_TIMES; k++) out[k] = -1;
  for (int k = 0; k < f->n; k++) out[f->can[k]] = said[k];
  return 1;
}

#endif
