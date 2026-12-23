#ifndef MAC_PINCH_TRACKPAD_H
#define MAC_PINCH_TRACKPAD_H

#import <AppKit/AppKit.h>
#include <math.h>

typedef BOOL (^MBPinchEmit)(int phase, NSPoint point, double magnification, int mods);
typedef NSPoint (^MBPinchPoint)(void);
typedef void (^MBPinchWheel)(NSPoint point, double magnification);

typedef NS_ENUM(NSUInteger, MBPinchMode) {
  MBPinchIdle, MBPinchClaimed, MBPinchDeclined,
};

@interface MBPinchTrackpad : NSObject
@property(nonatomic, readonly) BOOL tracksPan;
@property(nonatomic, readonly) BOOL coasting;
- (void)touches:(NSEvent *)event inView:(NSView *)view emit:(MBPinchEmit)emit hover:(void (^)(void))hover;
- (void)magnify:(NSEvent *)event mods:(int)mods point:(MBPinchPoint)point
           emit:(MBPinchEmit)emit wheel:(MBPinchWheel)wheel;
- (BOOL)suppressMouseAt:(NSTimeInterval)timestamp emit:(MBPinchEmit)emit;
- (BOOL)suppressScroll:(NSEvent *)event emit:(MBPinchEmit)emit;
- (void)endCoasting:(MBPinchEmit)emit;
- (void)cancel:(MBPinchEmit)emit;
@end

static const double kMBPinchTrackpadGain = 1.25;
static const NSTimeInterval kMBPinchMouseTakeover = 0.15;

@implementation MBPinchTrackpad {
  id<NSCopying> _ids[8];
  NSPoint _positions[8];
  NSUInteger _slotCount;
  MBPinchMode _mode;
  BOOL _magnifyActive;
  BOOL _usedIndirectTouches;
  BOOL _discardMagnifyTail;
  NSUInteger _revision;
  NSPoint _focalPt;
  int _lastMods;
  NSTimeInterval _lastTouchTs;
}

- (BOOL)tracksPan { return _mode == MBPinchClaimed && _usedIndirectTouches; }
- (BOOL)coasting { return self.tracksPan && !_magnifyActive; }

- (void)finish:(int)phase point:(NSPoint)point mag:(double)mag mods:(int)mods emit:(MBPinchEmit)emit {
  ++_revision;
  _mode = MBPinchIdle;
  _magnifyActive = NO;
  _usedIndirectTouches = NO;
  _slotCount = 0;
  for (NSUInteger i = 0; i < 8; ++i) _ids[i] = nil;
  if (emit) emit(phase, point, mag, mods);
}

- (void)cancel:(MBPinchEmit)emit {
  if (self.tracksPan && _magnifyActive) _discardMagnifyTail = YES;
  [self finish:4 point:_focalPt mag:0.0 mods:_lastMods emit:_mode == MBPinchIdle ? nil : emit];
}

- (void)endCoasting:(MBPinchEmit)emit {
  if (self.coasting) [self finish:3 point:_focalPt mag:0.0 mods:_lastMods emit:emit];
}

- (BOOL)suppressMouseAt:(NSTimeInterval)timestamp emit:(MBPinchEmit)emit {
  if (!self.tracksPan) return NO;
  if (_magnifyActive || timestamp - _lastTouchTs <= kMBPinchMouseTakeover) return YES;
  [self endCoasting:emit];
  return NO;
}

- (BOOL)suppressScroll:(NSEvent *)event emit:(MBPinchEmit)emit {
  if (!self.tracksPan) return NO;
  BOOL precise = event.hasPreciseScrollingDeltas;
  if (!self.coasting) return precise;
  if (!precise || (event.phase & (NSEventPhaseBegan | NSEventPhaseChanged))) [self endCoasting:emit];
  return NO;
}

- (void)touches:(NSEvent *)event inView:(NSView *)view emit:(MBPinchEmit)emit hover:(void (^)(void))hover {
  id<NSCopying> ids[8] = {nil};
  NSPoint positions[8];
  NSUInteger count = 0, common = 0;
  NSPoint delta = NSZeroPoint;
  for (NSTouch *touch in [event touchesMatchingPhase:NSTouchPhaseTouching inView:view]) {
    if (touch.type != NSTouchTypeIndirect) continue;
    if (count == 8) break;
    ids[count] = touch.identity;
    NSPoint pos = positions[count++] = touch.normalizedPosition;
    if (!self.tracksPan) continue;
    for (NSUInteger i = 0; i < _slotCount; ++i) {
      if (![(id)_ids[i] isEqual:touch.identity]) continue;
      NSSize size = touch.deviceSize;
      if (!isfinite(size.width) || !isfinite(size.height) || size.width <= 1.0 || size.height <= 1.0)
        size = NSMakeSize(384.0, 240.0);
      delta.x += (pos.x - _positions[i].x) * size.width;
      delta.y -= (pos.y - _positions[i].y) * size.height;
      ++common;
      break;
    }
  }
  if (count >= 3 && self.tracksPan) {
    [self cancel:emit];
    return;
  }
  for (NSUInteger i = 0; i < count; ++i) {
    _ids[i] = ids[i];
    _positions[i] = positions[i];
  }
  for (NSUInteger i = count; i < _slotCount; ++i) _ids[i] = nil;
  _slotCount = count;
  _lastTouchTs = event.timestamp;
  if (!self.tracksPan) return;
  if (count == 0) {
    if (_magnifyActive) _discardMagnifyTail = YES;
    [self finish:3 point:_focalPt mag:0.0 mods:_lastMods emit:emit];
    if (hover) hover();
  } else if (common && (delta.x != 0.0 || delta.y != 0.0)) {
    // A new or lifted finger contributes nothing to the translation step.
    _focalPt.x += kMBPinchTrackpadGain * delta.x / common;
    _focalPt.y += kMBPinchTrackpadGain * delta.y / common;
    if (emit) emit(2, _focalPt, 0.0, _lastMods);
  }
}

- (void)magnify:(NSEvent *)event mods:(int)mods point:(MBPinchPoint)point
           emit:(MBPinchEmit)emit wheel:(MBPinchWheel)wheel {
  NSEventPhase ep = event.phase;
  int phase = ep & NSEventPhaseBegan ? 1 : ep & NSEventPhaseEnded ? 3 : ep & NSEventPhaseCancelled ? 4
                : ep & (NSEventPhaseChanged | NSEventPhaseStationary) ? 2 : 0;
  double mag = event.magnification;
  if (!emit || phase == 0) {
    if (mag != 0.0) wheel(point(), mag);
    return;
  }
  if (phase == 1) _discardMagnifyTail = NO;
  if (_discardMagnifyTail) {
    if (phase >= 3) _discardMagnifyTail = NO;
    return;
  }

  BOOL pan = self.tracksPan;
  if (phase >= 3) {
    _magnifyActive = NO;
    if (phase == 3 && pan && _slotCount > 0) return;
    double terminalMag = _usedIndirectTouches ? 0.0 : mag;
    [self finish:phase point:pan ? _focalPt : point() mag:terminalMag mods:mods emit:emit];
    return;
  }
  if (phase == 1 && pan && _slotCount > 0) {
    _magnifyActive = YES;
    _lastMods = mods;
    if (mag != 0.0) emit(2, _focalPt, mag, mods);
    return;
  }
  if (phase == 1 || !pan) _focalPt = point();
  _lastMods = mods;
  _magnifyActive = YES;
  if (phase == 1) _usedIndirectTouches = _slotCount > 0;
  if (_mode == MBPinchIdle || phase == 1) _mode = MBPinchDeclined;

  NSUInteger revision = ++_revision;
  NSPoint focalPt = _focalPt;
  BOOL handled = emit(phase, focalPt, mag, mods);
  if (_revision != revision) return;
  if (handled && (phase == 1 || !_usedIndirectTouches)) {
    _mode = MBPinchClaimed;
    if (self.tracksPan && _slotCount >= 3) [self cancel:emit];
  }
  if (!handled && mag != 0.0 && !pan) wheel(focalPt, mag);
}
@end

#endif
