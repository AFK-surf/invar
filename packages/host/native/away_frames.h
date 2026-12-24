#ifndef MB_AWAY_FRAMES_H
#define MB_AWAY_FRAMES_H

// How often a surface embedded in another program's window, out of sight, builds a frame for what comes from outside
// (a page's words, what was posted, a worker's wake), shared by win_app.c, mac_app.m and their tests. One for each
// thing said while little is; a page that never stops (a video telling where it is) as often as MB_AWAY_FRAMES_A_SECOND
// and no more, whatever comes meanwhile taken by the next. MB_AWAY_FRAMES_AT_ONCE first: a page as it loads asks the
// app for its files one after another, and waits for each.
#define MB_AWAY_FRAMES_AT_ONCE 60
#define MB_AWAY_FRAMES_A_SECOND 10.0

typedef struct {
  double spent, at;  // the frames counted as of `at` (ms), fewer as time passes; all zero: none
  double due;        // when the one put off may be built (ms; 0: none put off)
} MbAwayFrames;

// A frame to build at `now`: 1 with it counted, 0 with it put off till `due`.
static inline int mb_away_frame_take(MbAwayFrames *a, double now) {
  double back = now > a->at ? (now - a->at) * MB_AWAY_FRAMES_A_SECOND / 1000.0 : 0.0;
  a->spent = a->spent > back ? a->spent - back : 0.0;
  a->at = now;
  if (a->spent <= MB_AWAY_FRAMES_AT_ONCE - 1 + 1e-6) {
    a->spent += 1.0;
    a->due = 0.0;
    return 1;
  }
  a->due = now + (a->spent - (MB_AWAY_FRAMES_AT_ONCE - 1)) * 1000.0 / MB_AWAY_FRAMES_A_SECOND;
  return 0;
}

// Whether the one put off is due at `now`: told once.
static inline int mb_away_frame_due(MbAwayFrames *a, double now) {
  if (a->due <= 0.0 || now < a->due) return 0;
  a->due = 0.0;
  return 1;
}

#endif
