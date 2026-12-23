#import "mac_pinch_trackpad.h"
#include <assert.h>
#include <stdio.h>

@interface TestTouch : NSObject
@property(nonatomic, copy) NSString *identity;
@property(nonatomic) NSPoint normalizedPosition;
@property(nonatomic) NSSize deviceSize;
@property(nonatomic) NSTouchType type;
@end
@implementation TestTouch
@end

@interface TestEvent : NSObject
@property(nonatomic, copy) NSSet *contacts;
@property(nonatomic) NSEventPhase phase;
@property(nonatomic) NSTimeInterval timestamp;
@property(nonatomic) double magnification;
@property(nonatomic) BOOL hasPreciseScrollingDeltas;
- (NSSet *)touchesMatchingPhase:(NSTouchPhase)phase inView:(NSView *)view;
@end
@implementation TestEvent
- (NSSet *)touchesMatchingPhase:(NSTouchPhase)phase inView:(NSView *)view {
  assert(phase == NSTouchPhaseTouching && view == nil);
  return self.contacts;
}
@end

static TestTouch *touch(NSString *identity, double x, double y) {
  TestTouch *t = [TestTouch new];
  t.identity = identity;
  t.normalizedPosition = NSMakePoint(x, y);
  t.deviceSize = NSMakeSize(320, 160);
  t.type = NSTouchTypeIndirect;
  return t;
}

@interface Fixture : NSObject
@property(nonatomic, strong) MBPinchTrackpad *pinch;
@property(nonatomic, strong) NSMutableArray<NSNumber *> *phases;
@property(nonatomic, copy) MBPinchEmit emit;
@property(nonatomic) NSPoint focal;
@property(nonatomic) NSPoint cursor;
@property(nonatomic) double mag;
@property(nonatomic) int reads;
@property(nonatomic) int wheels;
@property(nonatomic) int hover;
- (instancetype)initClaim:(BOOL)claim;
- (void)touches:(NSArray<TestTouch *> *)contacts;
- (void)magnify:(NSEventPhase)phase mag:(double)mag;
@end
@implementation Fixture
- (instancetype)initClaim:(BOOL)claim {
  self = [super init];
  if (!self) return nil;
  _pinch = [MBPinchTrackpad new];
  _phases = [NSMutableArray new];
  _cursor = NSMakePoint(100, 100);
  __weak Fixture *weak = self;
  _emit = ^BOOL(int phase, NSPoint p, double mag, int mods) {
    Fixture *f = weak;
    assert(mods == 4);
    [f.phases addObject:@(phase)];
    f.focal = p;
    f.mag = mag;
    return claim;
  };
  return self;
}
- (void)touches:(NSArray<TestTouch *> *)contacts {
  TestEvent *event = [TestEvent new];
  event.contacts = [NSSet setWithArray:contacts];
  event.timestamp = 1.0;
  [_pinch touches:(NSEvent *)event inView:nil emit:_emit hover:^{ ++self.hover; }];
}
- (void)magnify:(NSEventPhase)phase mag:(double)mag {
  TestEvent *event = [TestEvent new];
  event.phase = phase;
  event.magnification = mag;
  BOOL tracked = _pinch.tracksPan;
  [_pinch magnify:(NSEvent *)event mods:4 point:^{ ++self.reads; return self.cursor; } emit:_emit
            wheel:^(NSPoint p, double m) {
    assert(NSEqualPoints(p, self.cursor) && m == mag);
    ++self.wheels;
  }];
  if (tracked && !_pinch.tracksPan && phase == NSEventPhaseEnded) ++_hover;
}
@end

static Fixture *begin(BOOL claim) {
  Fixture *f = [[Fixture alloc] initClaim:claim];
  [f touches:@[touch(@"a", 0.25, 0.25), touch(@"b", 0.75, 0.75)]];
  [f magnify:NSEventPhaseBegan mag:0];
  return f;
}

static Fixture *lift_one(BOOL magnifyFirst) {
  Fixture *f = begin(YES);
  if (magnifyFirst) [f magnify:NSEventPhaseEnded mag:0];
  [f touches:@[touch(@"a", 0.25, 0.25)]];
  if (!magnifyFirst) [f magnify:NSEventPhaseEnded mag:0];
  assert(f.pinch.coasting && [f.phases isEqual:@[@1]]);
  return f;
}

static void h1(void) {
  Fixture *f = begin(YES);
  TestTouch *a = touch(@"a", 0.375, 0.375);
  TestTouch *b = touch(@"b", 0.75, 0.75);
  [f touches:@[b, a]];
  assert(NSEqualPoints(f.focal, NSMakePoint(125, 87.5)) && f.mag == 0);
  f.cursor = NSMakePoint(400, 300);
  [f magnify:NSEventPhaseChanged mag:0.25];
  assert(NSEqualPoints(f.focal, NSMakePoint(125, 87.5)) && f.mag == 0.25 && f.reads == 1);
}
static void h2(void) {
  for (int order = 0; order < 2; ++order) {
    Fixture *f = lift_one(order);
    TestTouch *a = touch(@"a", 0.375, 0.375);
    a.deviceSize = NSMakeSize(NAN, 1);
    [f touches:@[a]];
    assert(NSEqualPoints(f.focal, NSMakePoint(160, 62.5)) && f.mag == 0);
    assert([f.pinch suppressMouseAt:1.125 emit:f.emit]);
    assert([f.phases isEqual:(@[@1, @2])]);
  }
}
static void h3(void) {
  Fixture *f = lift_one(YES);
  [f touches:@[touch(@"a", 0.375, 0.25)]];
  NSPoint focal = f.focal;
  [f touches:@[touch(@"a", 0.375, 0.25), touch(@"c", 1, 1)]];
  f.cursor = NSMakePoint(400, 300);
  [f magnify:NSEventPhaseBegan mag:0.25];
  assert(NSEqualPoints(f.focal, focal) && f.reads == 1 && f.mag == 0.25);
  assert([f.phases isEqual:(@[@1, @2, @2])]);
}
static void h4(void) {
  for (int order = 0; order < 2; ++order) {
    Fixture *f = begin(YES);
    if (order) [f magnify:NSEventPhaseEnded mag:0];
    [f touches:@[]];
    if (!order) [f magnify:NSEventPhaseEnded mag:0];
    [f touches:@[]];
    assert(!f.pinch.tracksPan && [f.phases isEqual:(@[@1, @3])] && f.hover == 1);
  }
  Fixture *f = lift_one(YES);
  [f touches:@[]];
  assert(!f.pinch.tracksPan && [f.phases isEqual:(@[@1, @3])] && f.hover == 1);
}
static void h5(void) {
  Fixture *f = [[Fixture alloc] initClaim:YES];
  [f magnify:NSEventPhaseNone mag:0.25];
  assert(f.wheels == 1 && f.phases.count == 0);
  [f magnify:NSEventPhaseBegan mag:0];
  f.cursor = NSMakePoint(280, 170);
  [f magnify:NSEventPhaseStationary mag:0.25];
  assert(NSEqualPoints(f.focal, f.cursor) && ![f.pinch suppressMouseAt:1.0 emit:f.emit]);
  [f magnify:NSEventPhaseEnded mag:0];
  assert([f.phases isEqual:(@[@1, @2, @3])] && f.wheels == 1 && f.hover == 0);
}
static void h6(void) {
  Fixture *f = begin(NO);
  [f touches:@[touch(@"a", 0.5, 0.5)]];
  [f magnify:NSEventPhaseChanged mag:0.25];
  [f magnify:NSEventPhaseEnded mag:0];
  [f touches:@[touch(@"a", 0.75, 0.75)]];
  assert(f.wheels == 1 && [f.phases isEqual:(@[@1, @2, @3])]);
  assert(![f.pinch suppressMouseAt:1.0 emit:f.emit] && !f.pinch.coasting);
}
static void h7(void) {
  // The view's lifecycle and touchesCancelled hooks all use cancel.
  for (int coasting = 0; coasting < 2; ++coasting) {
    Fixture *f = coasting ? lift_one(NO) : begin(YES);
    [f.pinch cancel:f.emit];
    [f.pinch cancel:f.emit];
    assert([f.phases isEqual:(@[@1, @4])] && !f.pinch.tracksPan);
  }
  Fixture *f = begin(YES);
  [f touches:@[touch(@"a", 0, 0), touch(@"b", 0, 0), touch(@"c", 0, 0)]];
  [f magnify:NSEventPhaseChanged mag:0.25];
  [f magnify:NSEventPhaseEnded mag:0];
  assert([f.phases isEqual:(@[@1, @4])] && !f.pinch.tracksPan);
  f = begin(NO);
  [f.pinch cancel:f.emit];
  assert([f.phases isEqual:(@[@1, @4])]);
  f = lift_one(YES);
  assert(![f.pinch suppressMouseAt:1.151 emit:f.emit] && [f.phases isEqual:(@[@1, @3])]);
  f = lift_one(YES);
  // Click, wheel and window-exit preemption share endCoasting.
  [f.pinch endCoasting:f.emit];
  [f.pinch endCoasting:f.emit];
  assert([f.phases isEqual:(@[@1, @3])] && !f.pinch.tracksPan);
}

static void h8(void) {
  NSArray *three = @[touch(@"a", 0, 0), touch(@"b", 0, 0), touch(@"c", 0, 0)];
  for (int beforeBegan = 0; beforeBegan < 2; ++beforeBegan) {
    Fixture *f = beforeBegan ? [[Fixture alloc] initClaim:NO] : begin(NO);
    [f touches:three];
    if (beforeBegan) [f magnify:NSEventPhaseBegan mag:0.125];
    [f magnify:NSEventPhaseChanged mag:0.25];
    [f magnify:NSEventPhaseEnded mag:0];
    assert(!f.pinch.tracksPan && [f.phases isEqual:(@[@1, @2, @3])]);
    assert(f.wheels == 1 + beforeBegan);
  }
}

static void h9(void) {
  TestEvent *wheel = [TestEvent new];
  wheel.phase = NSEventPhaseChanged;
  wheel.hasPreciseScrollingDeltas = YES;
  Fixture *tracked = begin(YES);
  assert([tracked.pinch suppressScroll:(NSEvent *)wheel emit:tracked.emit]);
  assert([tracked.phases isEqual:@[@1]] && tracked.pinch.tracksPan);

  Fixture *legacy = [[Fixture alloc] initClaim:YES];
  [legacy magnify:NSEventPhaseBegan mag:0];
  assert(![legacy.pinch suppressScroll:(NSEvent *)wheel emit:legacy.emit]);
  assert([legacy.phases isEqual:@[@1]] && !legacy.pinch.tracksPan);

  Fixture *coast = lift_one(YES);
  wheel.hasPreciseScrollingDeltas = NO;
  wheel.phase = NSEventPhaseNone;
  assert(![coast.pinch suppressScroll:(NSEvent *)wheel emit:coast.emit]);
  assert([coast.phases isEqual:(@[@1, @3])] && !coast.pinch.coasting);
}

static void h10(void) {
  Fixture *f = begin(YES);
  [f touches:@[]];
  assert([f.phases isEqual:(@[@1, @3])] && !f.pinch.tracksPan && f.hover == 1);
  [f touches:@[touch(@"new", 0.5, 0.5)]];
  [f magnify:NSEventPhaseChanged mag:0.25];
  [f magnify:NSEventPhaseEnded mag:0];
  assert([f.phases isEqual:(@[@1, @3])] && f.hover == 1 && f.wheels == 0);
  assert(!f.pinch.coasting);
  [f magnify:NSEventPhaseBegan mag:0.25];
  assert([f.phases isEqual:(@[@1, @3, @1])] && f.pinch.tracksPan);

  // If magnify ended first, the next contactless Changed belongs to a new stream.
  for (int claim = 0; claim < 2; ++claim) {
    f = lift_one(YES);
    [f touches:@[]];
    MBPinchEmit record = f.emit;
    f.emit = ^BOOL(int phase, NSPoint point, double mag, int mods) {
      record(phase, point, mag, mods);
      return claim != 0;
    };
    f.cursor = NSMakePoint(300, 200);
    [f magnify:NSEventPhaseChanged mag:0.25];
    assert([f.phases isEqual:(@[@1, @3, @2])] && f.hover == 1);
    assert(NSEqualPoints(f.focal, f.cursor) && f.mag == 0.25);
    assert(f.wheels == (claim ? 0 : 1) && !f.pinch.tracksPan);
    [f magnify:NSEventPhaseEnded mag:0];
    assert([f.phases isEqual:(@[@1, @3, @2, @3])]);
  }
}

static void h11(void) {
  Fixture *f = [[Fixture alloc] initClaim:YES];
  MBPinchEmit record = f.emit;
  __weak MBPinchTrackpad *pinch = f.pinch;
  f.emit = ^BOOL(int phase, NSPoint point, double mag, int mods) {
    if (phase == 1) {
      record(phase, point, mag, mods);
      [pinch cancel:record];
      return YES;
    }
    return record(phase, point, mag, mods);
  };
  [f touches:@[touch(@"a", 0, 0), touch(@"b", 0, 0)]];
  [f magnify:NSEventPhaseBegan mag:0.25];
  assert([f.phases isEqual:(@[@1, @4])] && !f.pinch.tracksPan);
  [f.pinch cancel:record];
  assert([f.phases isEqual:(@[@1, @4])]);
}

int main(void) {
  @autoreleasepool {
    NSTimeInterval start = NSProcessInfo.processInfo.systemUptime;
    void (*tests[])(void) = {h1, h2, h3, h4, h5, h6, h7, h8, h9, h10, h11};
    NSUInteger count = sizeof(tests) / sizeof(tests[0]);
    for (NSUInteger i = 0; i < count; ++i) {
      tests[i]();
      printf("H%lu passed\n", (unsigned long)i + 1);
    }
    printf("mac_pinch_trackpad_test: %lu/%lu passed (%.3f ms)\n",
           (unsigned long)count, (unsigned long)count,
           (NSProcessInfo.processInfo.systemUptime - start) * 1000.0);
  }
  return 0;
}
