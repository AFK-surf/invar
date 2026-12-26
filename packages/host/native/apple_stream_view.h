// What a stream (apple_stream.m), the native view that shows it (kind 4, apple_views.m) and the renderer of its window
// (apple_render.m) ask one another of it, besides what apple.h says.
#pragma once
#import <CoreGraphics/CoreGraphics.h>

// ---- the renderer ----

// the window drawn now (mb_render_use), whose picture a snapshot is
int mb_render_wid(void);
// whether window `wid` is drawn on transparent ground (mb_render_set_clear)
int mb_render_clear_of(int wid);
// Window `wid`'s next frame is to be seen at one refresh with what is given its time itself (a stream's picture of another
// shape: apple_stream_video.h), no sooner than `at` (s, CACurrentMediaTime's clock, between two refreshes): none of its
// frames is seen before the time this gives, whole refreshes later, by which a busy device has drawn it too. 0: it is not
// held, being sized, its frames seen with the transactions that size it.
double mb_render_hold(int wid, double at);
// that time while it is to come, else 0: a native view put elsewhere meanwhile looks till then as it did (apple_views.m)
double mb_render_held_till(int wid);

// ---- the views ----

// the window that shows stream sid in a view of kind 4, -1 none
int mb_views_stream_window(int sid);

// ---- the streams ----

// the frame stream sid shows, as it is seen, in sRGB's colours (an HDR one's brought down), the caller's to release;
// NULL none
CGImageRef mb_stream_copy_image(int sid);
