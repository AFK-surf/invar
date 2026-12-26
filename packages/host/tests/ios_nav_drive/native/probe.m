// What ios_nav_drive's app reads of the host it runs on and does to it as a person or the system would: the frames
// the host drew alone (apple_render.m's mb_render_drive_seen: each one's moment and instances before they are drawn
// out), a finger on the view (as UIKit hands one: a made UITouch), the system's back from beside the app
// (ios_system_back.h), the app sent away and back, the view laid out again (as rotating or a size class does), a frame
// asked for as the system would. Each after `ms`, on the main thread.
#import <UIKit/UIKit.h>
#include <string.h>
#include "../../ios_system_back.h"
#include "apple.h"

#define PROBE_MOST 2000
static double seen_at[PROBE_MOST];
static int32_t seen_n[PROBE_MOST];
static float *seen_inst[PROBE_MOST];
static int32_t seen;

static void probe_seen(double at, const float *inst, int32_t n) {
  if (seen >= PROBE_MOST) return;
  float *c = malloc(sizeof(float) * 64 * (size_t)(n > 0 ? n : 1));
  if (!c) return;
  memcpy(c, inst, sizeof(float) * 64 * (size_t)n);
  seen_at[seen] = at;
  seen_n[seen] = n;
  seen_inst[seen] = c;
  seen++;
}

void probe_begin(void) { mb_render_drive_seen = probe_seen; }
int32_t probe_seen_count(void) { return seen; }
double probe_seen_at(int32_t i) { return i >= 0 && i < seen ? seen_at[i] : -1; }
int32_t probe_seen_n(int32_t i) { return i >= 0 && i < seen ? seen_n[i] : 0; }
// (its instances into `out`, room for `room` floats: how many floats)
int32_t probe_seen_inst(int32_t i, float *out, int32_t room) {
  if (i < 0 || i >= seen) return 0;
  int32_t m = seen_n[i] * 64;
  if (m > room) m = room;
  memcpy(out, seen_inst[i], sizeof(float) * (size_t)m);
  return m;
}

static UIView *probe_view(void) {
  Class c = NSClassFromString(@"MBView");
  for (UIScene *sc in UIApplication.sharedApplication.connectedScenes) {
    if (![sc isKindOfClass:UIWindowScene.class]) continue;
    for (UIWindow *w in ((UIWindowScene *)sc).windows) {
      NSMutableArray<UIView *> *q = [NSMutableArray arrayWithObject:w];
      while (q.count) {
        UIView *v = q.firstObject;
        [q removeObjectAtIndex:0];
        if ([v isKindOfClass:c]) return v;
        [q addObjectsFromArray:v.subviews];
      }
    }
  }
  return nil;
}

@interface ProbeTouch : UITouch
@property(nonatomic) CGPoint at;
@property(nonatomic) NSTimeInterval stamp;
@property(nonatomic) UITouchPhase fakePhase;
@end
@implementation ProbeTouch
- (UITouchType)type { return UITouchTypeDirect; }
- (UITouchPhase)phase { return self.fakePhase; }
- (NSTimeInterval)timestamp { return self.stamp; }
- (CGPoint)locationInView:(UIView *)v { return self.at; }
@end
@interface ProbeEvent : UIEvent
@property(nonatomic, copy) NSSet<UITouch *> *touches;
@end
@implementation ProbeEvent
- (NSSet<UITouch *> *)allTouches { return self.touches; }
- (UIEventButtonMask)buttonMask { return 0; }
- (NSArray<UITouch *> *)coalescedTouchesForTouch:(UITouch *)u { return nil; }
@end

static void after(double ms, dispatch_block_t b) {
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(ms * 1e6)), dispatch_get_main_queue(), b);
}

// A finger down at (x, y) after `ms`, moved to (x2, y) over a few steps and lifted, or `held` there till the system's
// back has been asked for (probe_back_after) and a little longer.
static dispatch_block_t held_up;
void probe_drag_after(double ms, double x, double y, double x2, int32_t held) {
  after(ms, ^{
    UIView *v = probe_view();
    if (!v) return;
    ProbeTouch *t = [ProbeTouch new];
    t.at = CGPointMake(x, y);
    t.stamp = CACurrentMediaTime();
    t.fakePhase = UITouchPhaseBegan;
    ProbeEvent *e = [ProbeEvent new];
    e.touches = [NSSet setWithObject:t];
    [v touchesBegan:e.touches withEvent:e];
    for (int i = 1; i <= 4; i++) {
      t.at = CGPointMake(x + (x2 - x) * i / 4.0, y);
      t.stamp = CACurrentMediaTime();
      t.fakePhase = UITouchPhaseMoved;
      [v touchesMoved:e.touches withEvent:e];
    }
    dispatch_block_t lift = ^{
      t.fakePhase = UITouchPhaseEnded;
      t.stamp = CACurrentMediaTime();
      [v touchesEnded:e.touches withEvent:e];
    };
    if (held) held_up = lift;
    else lift();
  });
}

void mb_host_request_frame(void);
// The system's back asked for from beside the app after `ms`, `times` in a row as a finger taps for it. How many of
// them were taken is known (-1 till then) once what they did has had time to end, a frame asked for there: none before.
static int32_t back_taken = -1;
void probe_back_after(double ms, int32_t times) {
  back_taken = -1;
  after(ms, ^{
    sb_run(@[ @"--system-back", @(times).stringValue ], ^(NSDictionary *said) {
      if (held_up) after(100, held_up);
      held_up = nil;
      after(1500, ^{
        back_taken = said[@"error"] ? -2 : [said[@"went"] intValue];
        mb_host_request_frame();
      });
    });
  });
}
int32_t probe_back_taken(void) { return back_taken; }

// The app sent to the background after `ms` and brought back `back` ms later, as the system tells it.
void probe_away_after(double ms, double back) {
  after(ms, ^{
    NSNotificationCenter *nc = NSNotificationCenter.defaultCenter;
    [nc postNotificationName:UIApplicationDidEnterBackgroundNotification object:UIApplication.sharedApplication];
    after(back, ^{
      [nc postNotificationName:UIApplicationWillEnterForegroundNotification object:UIApplication.sharedApplication];
    });
  });
}

// The view laid out again after `ms` at `dh` points shorter (0: as it was), as a rotation or a size class changes it:
// its frame drawn there and then (ios_app.m's layoutSubviews).
void probe_resize_after(double ms, double dh) {
  after(ms, ^{
    UIView *v = probe_view();
    CGRect f = v.superview ? v.superview.bounds : v.frame;
    f.size.height -= dh;
    v.frame = f;
    [v layoutIfNeeded];
  });
}

// A frame asked for after `ms`, as anything outside the app's frames asks one.
void probe_frame_after(double ms) {
  after(ms, ^{ mb_host_request_frame(); });
}

// The run's end, its word said.
void probe_say(const char *s, int32_t n) { fprintf(stderr, "%.*s\n", (int)n, s); }
