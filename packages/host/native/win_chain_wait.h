#ifndef MB_WIN_CHAIN_WAIT_H
#define MB_WIN_CHAIN_WAIT_H

// A strict transparent surface (clear_bg: never drawn opaque over what is under it) whose composed swap chain cannot be
// made (no DirectComposition: a remote session, a driver's reset, INVAR_NO_DCOMP) waits for it alone, drawing nothing,
// while the device and every other surface go on (win_render.cpp win_device_rebuild, win_chain_try). It tries again
// after each of these, doubling from 100 ms up to 30 s: past a few tries a DirectComposition that stays away costs
// one wake of that surface's in 30 s, and what can bring it back (a display changed, a session connected or unlocked,
// the device made again) tries at once (mb_render_chains_retry_now). A transparent surface opted in to an opaque chain
// of its own meanwhile (clear_bg 2: hostapi embed_attach's opaque_fallback) is drawn on that one while it waits, its
// composed chain tried on the same backoff and taken back once made (win_chain_back_try). Pure, shared with
// hotkey_and_single_instance_test.c.
#define MB_WIN_CHAIN_RETRY_FIRST_MS 100.0
#define MB_WIN_CHAIN_RETRY_MOST_MS 30000.0

// How long after its `tries`-th failed try (0 the first) a waiting surface tries again (ms).
static inline double mb_win_chain_retry_ms(int tries) {
  double d = MB_WIN_CHAIN_RETRY_FIRST_MS;
  for (int i = 0; i < tries && d < MB_WIN_CHAIN_RETRY_MOST_MS; i++) d *= 2.0;
  return d < MB_WIN_CHAIN_RETRY_MOST_MS ? d : MB_WIN_CHAIN_RETRY_MOST_MS;
}

// Whether a device made again stands (win_device_rebuild): the first window (`first_ok`: 1 where it is not open, or
// open and drawn), and of the others any drawn (`any_ok`) or waiting for their composed chain (`waiting`), where any
// is open (`any_open`). A strict surface that waits holds nothing back; only the first window is required.
static inline int mb_win_rebuild_stands(int any_open, int first_ok, int any_ok, int waiting) {
  if (!any_open) return 1;
  if (!first_ok) return 0;
  return any_ok || waiting > 0;
}

#endif
