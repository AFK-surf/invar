// A layer's old look kept for a little while (apple_views.m, apple_stream_video.h). A layer put elsewhere is seen there with
// its transaction, the canvas of a window that is held (apple_stream_view.h mb_render_hold) only from a time on: till then
// what is put elsewhere under it looks as it did.
#pragma once
#import <QuartzCore/QuartzCore.h>

// Layer `l` looks till `till` (s, CACurrentMediaTime's clock) as with the transform `look`, about its anchor point, and from
// then on as it is. `till` past: as it is from now on.
static void layer_looks_till(CALayer *l, CATransform3D look, double till) {
  double now = CACurrentMediaTime();
  if (till <= now) {
    [l removeAnimationForKey:@"invar.look"];
    return;
  }
  CABasicAnimation *a = [CABasicAnimation animationWithKeyPath:@"transform"];
  a.fromValue = a.toValue = [NSValue valueWithCATransform3D:look];
  // (begun before now, so that no refresh is too early for it)
  a.beginTime = [l convertTime:now fromLayer:nil] - 1;
  a.duration = till - now + 1;
  [l addAnimation:a forKey:@"invar.look"];
}
