// The phase a smooth scroll in a surface's points is told the app with (linux_app.c's scroll, ui's on_wheel): 2 a stop
// (the fingers lifted, no delta of its own), 1 a touchpad's fingers moving (a touchpad is sure to say their stop), 0
// another smooth source's sample (a TrackPoint's, a continuous wheel's: it may never say a stop, its end the wheel
// resting).
#ifndef MB_SCROLL_PHASE_H
#define MB_SCROLL_PHASE_H

static inline int mb_scroll_phase(int stop, int touchpad) { return stop ? 2 : touchpad ? 1 : 0; }

#endif
