#ifndef MB_WIN_FLIGHT_H
#define MB_WIN_FLIGHT_H

// How many of a window's frames may be in flight on the device (submitted, not yet done), as pure decisions shared
// with hotkey_and_single_instance_test.c (win_render.cpp win_flight_*). Each frame presented marks an event query; a
// frame is not encoded nor submitted while the window has as many in flight as it may (it is skipped, its changes kept
// for the next, and the window's thread goes back to its messages): what the app asks is never queued faster than the
// device draws it.
//
// A swap chain's latency (SetMaximumFrameLatency) does not hold this: a software adapter (WARP, the Basic Render Driver
// a machine with no GPU of its own, a remote or a virtual one, has) takes the Present at once and rasterizes on threads
// of its own, so frames queued without bound, and whatever then waited for the device to be idle (a swap chain
// released as a window closed) held the thread for as long as all of them took (50 s measured, a full-screen shader of
// 48 samples redrawn each 16 ms).

// One in flight on a software adapter (each frame costs much, none queued behind another), two on a GPU (as its swap
// chains' latency: a frame encoded while the one before is drawn, the display's beat kept).
static inline int mb_win_flight_cap(int software) { return software ? 1 : 2; }

// Whether a frame in flight since `marked_ms` is taken as done at `now_ms` though its query has not said so: never on a
// software adapter (its queries say it surely, a frame's taking long is what is held back), on a GPU after two of the
// display's beats (`beat_ms`, kept within 4 to 50 ms: a driver's query that never answers holds no window's frames).
static inline int mb_win_flight_expired(int software, double marked_ms, double now_ms, double beat_ms) {
  if (software || marked_ms <= 0.0) return 0;
  if (!(beat_ms >= 4.0)) beat_ms = 4.0;
  if (beat_ms > 50.0) beat_ms = 16.0;
  return now_ms - marked_ms >= beat_ms * 2.0;
}

// Whether the frame is skipped: as many in flight as the window may have, and the frame not one that must be presented
// (a held window's first, shown once the compositor has it).
static inline int mb_win_flight_skips(int in_flight, int cap, int must_present) {
  return !must_present && in_flight >= cap;
}

#endif
