// Sheets asked for faster than they can be shown, on iOS (apple_views.m: the Files sheet that asks where a kept file
// goes). UIKit shows one at a time. One asked for while another is still on its way is refused, and only the log says
// so: no delegate is told, and presentedViewController does not show the other one yet. So each waits here for its
// turn, and is tried again while something else comes or goes: until five seconds after its first try, when it is given
// up and its owner told. One that is shown has its turn until it has left the screen, which is looked for: UIKit tells
// no one of a sheet that the app closes, and its controller may be held long after. All on the main thread. Foundation
// alone, so that packages/host/tests/apple_sheet_queue_test.m runs it on macOS against a screen of its own.
#pragma once

#import <Foundation/Foundation.h>
#include <time.h>

// what came of asking for one's sheet
typedef NS_ENUM(NSInteger, MBSheetResult) {
  MBSheetAsked,   // UIKit has it: `shown` or `refused` is told of it later
  MBSheetNotNow,  // something else is coming or going
  MBSheetNever,   // it is no longer wanted
};

// from one try to the next, and one look at the screen to the next; and how long is waited in vain (ns)
static const uint64_t kSheetAgain = 200 * NSEC_PER_MSEC, kSheetWait = 5 * NSEC_PER_SEC;

@interface MBSheetQueue : NSObject
@property(nonatomic, copy) MBSheetResult (^show)(id one);
// whether one's sheet, shown before, is still on the screen; and what to do once it is not
@property(nonatomic, copy) BOOL (^up)(id one);
@property(nonatomic, copy) void (^left)(id one);
// one that no sheet comes for: tried in vain, or no longer wanted
@property(nonatomic, copy) void (^giveUp)(id one);
// the time (ns), which only goes on, and what runs `next` once `ns` of it have passed
@property(nonatomic, copy) uint64_t (^clock)(void);
@property(nonatomic, copy) void (^later)(uint64_t ns, dispatch_block_t next);
- (void)add:(id)one;
// taken out while it waits: NO where it does not (its sheet was asked for, or is over)
- (BOOL)drop:(id)one;
// its sheet has come up
- (void)shown:(id)one;
// its sheet never came: it is tried again, before the others
- (void)refused:(id)one;
@end

@implementation MBSheetQueue {
  NSMutableArray *_waiting;
  id _asked;        // the one whose sheet is coming or up
  uint64_t _until;  // when that one, or else the first waiting, is given up: 0 before its first try
  BOOL _soon;       // the first waiting is tried again in a moment
}
- (instancetype)init {
  if ((self = [super init])) {
    _waiting = [NSMutableArray new];
    _clock = ^{ return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); };
    _later = ^(uint64_t ns, dispatch_block_t next) {
      dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)ns), dispatch_get_main_queue(), next);
    };
  }
  return self;
}
- (void)add:(id)one {
  [_waiting addObject:one];
  [self next];
}
- (BOOL)drop:(id)one {
  NSUInteger i = [_waiting indexOfObjectIdenticalTo:one];
  if (i == NSNotFound) return NO;
  [_waiting removeObjectAtIndex:i];
  if (i == 0 && !_asked) _until = 0;
  return YES;
}
- (void)shown:(id)one {
  if (one != _asked) return;
  if (self.up(one)) {
    self.later(kSheetAgain, ^{ [self shown:one]; });
    return;
  }
  self.left(one);
  [self over];
}
- (void)refused:(id)one {
  if (one != _asked) return;
  uint64_t now = self.clock();
  if (now >= _until) {
    self.giveUp(one);
    [self over];
    return;
  }
  _asked = nil;
  [_waiting insertObject:one atIndex:0];
  _soon = YES;
  // (the last try as its time is up)
  self.later(MIN(kSheetAgain, _until - now), ^{
    self->_soon = NO;
    [self next];
  });
}
- (void)over {
  _asked = nil;
  _until = 0;
  [self next];
}
- (void)next {
  while (!_asked && !_soon && _waiting.count) {
    id one = _asked = _waiting.firstObject;
    [_waiting removeObjectAtIndex:0];
    if (!_until) _until = self.clock() + kSheetWait;
    MBSheetResult r = self.show(one);
    if (r == MBSheetNotNow) {
      [self refused:one];
    } else if (r == MBSheetNever) {
      self.giveUp(one);
      _asked = nil;
      _until = 0;
    }
  }
}
@end
