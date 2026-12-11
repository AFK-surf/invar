#ifndef MB_WIN_FLIGHT_H
#define MB_WIN_FLIGHT_H

// How many of a window's frames may be in flight on the device (submitted, not yet drawn), as pure decisions shared
// with hotkey_and_single_instance_test.c (win_render.cpp win_fence_*, win_app.c draw_frame).
//
// Each frame that submits work ends with one pixel of what it was drawn into (its canvas, where all of a frame's drawing
// lands; the swap chain's buffer only for a frame drawn straight into it, read before it is presented: win_render.cpp
// win_fence_mark) copied into a 1x1 staging texture, its fence; the frame is drawn when that texture maps
// (Map(READ, DO_NOT_WAIT): S_OK). A pixel cannot be read before it is drawn, so the fence is never early; and asking
// it never yields to the device's threads (measured on WARP: under 0.1 ms each time, where GetData on an event query
// took up to 253 ms with WARP's rasterizer busy). While a window has as many in flight as it may, its next frame is not
// built (draw_frame, before the app's frame runs): what changed meanwhile is drawn by the first frame after.
//
// A swap chain's latency (SetMaximumFrameLatency) does not hold this: it holds Present back (WAS_STILL_DRAWING), and
// a Present refused leaves its frame's drawing submitted all the same (the frame is drawn before its Present), so on a
// software adapter frames of hundreds of ms each piled up behind refused Presents (50 s seen), and whatever then waited
// for the device to be idle (a swap chain released as a window closed) held the thread as long.

// One in flight on a software adapter (each frame costs much, none queued behind another), two on a GPU (as its swap
// chains' latency: a frame encoded while the one before is drawn, the display's beat kept).
static inline int mb_win_flight_cap(int software) { return software ? 1 : 2; }

// How long a frame's fence is waited for at most before it is taken as done (ms): past it the frame is let go of as
// if drawn, said on the log, and the window goes on as it did before frames were held at all; never a window held
// for good by a driver whose fence does not come. A GPU's frame takes a few ms, one past a second is a device in
// trouble (the system resets one at 2 s); a software adapter's took up to 2.6 s measured, 20 s is far past any.
static inline double mb_win_flight_limit_ms(int software) { return software ? 20000.0 : 1000.0; }

// Whether a fence marked at `marked_ms` is past its limit at `now_ms` (`limit_ms`: mb_win_flight_limit_ms, or a
// test's).
static inline int mb_win_flight_over_limit(double marked_ms, double now_ms, double limit_ms) {
  return marked_ms > 0.0 && now_ms - marked_ms >= limit_ms;
}

// Whether a window's next frame waits for what it has in flight (`in_flight` of `cap`): never one that must be
// presented (a held window's first, shown once the compositor has it), one the person is sizing (each size drawn as
// it goes), nor a window drawn into a texture (`texture`: no swap chain, nothing of its own in flight).
static inline int mb_win_flight_holds(int in_flight, int cap, int must_present, int sizing, int texture) {
  return !must_present && !sizing && !texture && in_flight >= cap;
}

// Whether a fence let go of at its limit is said on the log now: once in 5 s for each window at most (`said_ms`: when
// that window's last was, 0 none).
static inline int mb_win_flight_say_due(double said_ms, double now_ms) {
  return said_ms <= 0.0 || now_ms - said_ms >= 5000.0;
}

// Which of `n` kept graves (a closed window's resources, kept till the device has done with them) a new one goes in:
// a free one (`used[i]` 0), else the oldest (`put_at[i]` least), let go of first.
static inline int mb_win_grave_slot(const int *used, const double *put_at, int n) {
  int oldest = 0;
  for (int i = 0; i < n; i++) {
    if (!used[i]) return i;
    if (put_at[i] < put_at[oldest]) oldest = i;
  }
  return oldest;
}

#endif
