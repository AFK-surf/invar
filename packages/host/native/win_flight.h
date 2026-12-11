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
//
// A closed window's resources (win_render.cpp mb_render_forget, mb_render_reap) are kept with the newest fence of its
// frames in flight and let go of once that fence maps, with no limit; none in flight, at once; a ninth closed while
// eight are kept lets the oldest go at once. Nothing that draws frames waits for them. What that costs, said as it is:
// on a software adapter, releasing them once their own fence maps still waits (WARP's DestroyResource flushes the whole
// device) for the rest of the device's work in flight then, bounded by the frames each window may have in flight (one,
// mb_win_flight_cap) and by whatever an app draws outside its frames (bounded by the ui side); a release that takes
// MB_WIN_SLOW_SAY_MS or longer is said on the log (where D3D11 puts the destruction off to its deletion pool, the same
// wait falls in the next call on the context, which may be another window's frame). On a GPU it waits for nothing.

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

// Which of `n` kept graves (a closed window's resources, kept till their fence maps) a new one goes in: a free one
// (`used[i]` 0), else the oldest (`put_at[i]` least), let go of at once first.
static inline int mb_win_grave_slot(const int *used, const double *put_at, int n) {
  int oldest = 0;
  for (int i = 0; i < n; i++) {
    if (!used[i]) return i;
    if (put_at[i] < put_at[oldest]) oldest = i;
  }
  return oldest;
}

// How soon a kept grave's fence is asked again (ms), it kept `kept_ms` so far, the display's beat `beat_ms`: each beat
// for its first second (a fence maps within tens to hundreds of ms), then twice as long each second on, never longer
// than a second; a fence that never maps wakes a still process once a second, not every beat.
static inline double mb_win_grave_ask_in_ms(double kept_ms, double beat_ms) {
  if (beat_ms <= 0.0) beat_ms = 1.0;
  if (beat_ms >= 1000.0) return 1000.0;
  if (kept_ms < 1000.0) return beat_ms;
  double in = beat_ms;
  for (double past = kept_ms - 1000.0; past >= 0.0 && in < 1000.0; past -= 1000.0) in *= 2.0;
  return in < 1000.0 ? in : 1000.0;
}

// When the window's loop wakes next (ms, `now`'s clock; -1 not at all: nothing asked), a fence in flight reaching its
// limit `limit_in` ms from `now` (-1 none) taken in: a window held to it is asked then, whatever else the loop waits
// for or not (a window away, its frames deferred, asks nothing of its own).
static inline double mb_win_flight_wake_at(double next_wake, double limit_in, double now) {
  if (limit_in < 0.0) return next_wake;
  double at = now + limit_in;
  return next_wake < 0.0 || at < next_wake ? at : next_wake;
}

#endif
