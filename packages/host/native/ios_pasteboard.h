// Asynchronous serial UIPasteboard write queue, pending-write shadow, and background probe
// snapshot cache for the iOS host.
// Keeps UIPasteboard XPC (and Universal Clipboard waits) off the main thread while preserving
// strict FIFO ordering between queue submission and the pending shadow, input immutability,
// synchronous validation, worker-side secret expiry checks, async completion reporting for
// `clipboard_set*_then`, immediate same-process read-after-write visibility without
// dispatch_sync on the main thread, and O(1) main-thread paste-availability checks without
// touching UIPasteboard.generalPasteboard.
// Pure Foundation + ImageIO + GCD so unit tests compile and run directly on macOS; only the
// default UIPasteboard.generalPasteboard singleton requires UIKit on iOS.
#ifndef MB_IOS_PASTEBOARD_H
#define MB_IOS_PASTEBOARD_H

#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#include <TargetConditionals.h>
#include <math.h>
#include <os/lock.h>
#include <stdint.h>

#if TARGET_OS_IPHONE
#import <UIKit/UIKit.h>
#endif

typedef NS_ENUM(NSInteger, MBIosPasteboardWriteKind) {
  MBIosPasteboardWriteString = 0,
  MBIosPasteboardWriteItems = 1,
  MBIosPasteboardWriteImage = 2,
  MBIosPasteboardWriteSecretItems = 3,
};

@interface MBIosPasteboardWrite : NSObject
@property(nonatomic) MBIosPasteboardWriteKind kind;
@property(nonatomic, copy) NSString *text;
@property(nonatomic, copy) NSArray<NSDictionary<NSString *, id> *> *items;
@property(nonatomic, strong) id image;
@property(nonatomic, copy) NSData *imageData;
@property(nonatomic, copy) NSDictionary<NSString *, id> *options;
@property(nonatomic, strong) NSDate *expirationDate;
@end

@implementation MBIosPasteboardWrite
@end

typedef struct {
  BOOL probed;
  BOOL stale;
  BOOL hasStrings;
  BOOL hasImages;
  BOOL hasHtml;
  uint64_t probeSeq;
} MBIosPasteboardProbe;

typedef BOOL (^MBIosPasteboardApplyBlock)(MBIosPasteboardWrite *write);
typedef BOOL (^MBIosPasteboardProbeBlock)(MBIosPasteboardProbe *outProbe);
typedef void (^MBIosPasteboardCompleteBlock)(int32_t reqId, BOOL ok);

static inline BOOL mb_ios_pasteboard_shadow_expired(MBIosPasteboardWrite *pending) {
  return pending && pending.expirationDate && [pending.expirationDate timeIntervalSinceNow] <= 0.0;
}

static inline NSString *mb_ios_pasteboard_shadow_strings(MBIosPasteboardWrite *pending);
static inline NSData *mb_ios_pasteboard_shadow_image_data(MBIosPasteboardWrite *pending);
static inline NSData *mb_ios_pasteboard_shadow_html_data(MBIosPasteboardWrite *pending);

@interface MBIosPasteboardQueue : NSObject {
  os_unfair_lock _lock;
  uint64_t _nextSeq;
  uint64_t _pendingSeq;
  uint64_t _lastWriteSeq;
  MBIosPasteboardWrite *_pending;
  MBIosPasteboardApplyBlock _apply;
  MBIosPasteboardProbeBlock _probe;
  MBIosPasteboardCompleteBlock _complete;
  MBIosPasteboardProbe _probeSnapshot;
  uint64_t _probeGeneration;
  uint64_t _probeSnapshotGen;
  uint64_t _nextProbeSeq;
  BOOL _probeScheduled;
}
@property(nonatomic, readonly) dispatch_queue_t queue;
- (instancetype)initWithLabel:(const char *)label
                        apply:(MBIosPasteboardApplyBlock)apply
                     complete:(MBIosPasteboardCompleteBlock)complete;
- (instancetype)initWithLabel:(const char *)label
                        apply:(MBIosPasteboardApplyBlock)apply
                        probe:(MBIosPasteboardProbeBlock)probe
                     complete:(MBIosPasteboardCompleteBlock)complete;
- (int32_t)enqueue:(MBIosPasteboardWrite *)write reqId:(int32_t)reqId;
- (BOOL)copyPendingWrite:(MBIosPasteboardWrite **)outWrite;
- (void)scheduleProbe;
- (void)invalidateAndScheduleProbe;
- (MBIosPasteboardProbe)probeSnapshot;
- (void)waitUntilDrained;
@end

@implementation MBIosPasteboardQueue

- (instancetype)initWithLabel:(const char *)label
                        apply:(MBIosPasteboardApplyBlock)apply
                     complete:(MBIosPasteboardCompleteBlock)complete {
  return [self initWithLabel:label apply:apply probe:nil complete:complete];
}

- (instancetype)initWithLabel:(const char *)label
                        apply:(MBIosPasteboardApplyBlock)apply
                        probe:(MBIosPasteboardProbeBlock)probe
                     complete:(MBIosPasteboardCompleteBlock)complete {
  self = [super init];
  if (!self) return nil;
  _lock = OS_UNFAIR_LOCK_INIT;
  _apply = [apply copy];
  _probe = [probe copy];
  _complete = [complete copy];
  dispatch_queue_attr_t attr =
      dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0);
  _queue = dispatch_queue_create(label ?: "dev.invar.pasteboard", attr);
  return self;
}

- (void)_scheduleProbeLocked {
  if (!_probe || !_queue || _probeScheduled) return;
  _probeScheduled = YES;
  MBIosPasteboardProbeBlock probe = _probe;
  dispatch_async(_queue, ^{
    // Clear _probeScheduled and capture generation/write sequence as the probe begins executing
    // so (a) an invalidation arriving while queued is satisfied by this probe instead of being
    // rejected as stale, and (b) any change arriving while blocked in XPC queues one coalesced
    // follow-up probe behind it.
    os_unfair_lock_lock(&self->_lock);
    self->_probeScheduled = NO;
    uint64_t dispatchGen = self->_probeGeneration;
    uint64_t dispatchWriteSeq = self->_nextSeq;
    os_unfair_lock_unlock(&self->_lock);

    MBIosPasteboardProbe sampled = {0};
    BOOL ok = NO;
    @autoreleasepool {
      ok = probe(&sampled);
    }
    if (!ok) return;

    os_unfair_lock_lock(&self->_lock);
    if (self->_pendingSeq == 0 && self->_lastWriteSeq <= dispatchWriteSeq &&
        self->_probeGeneration == dispatchGen) {
      uint64_t pseq = ++self->_nextProbeSeq;
      if (pseq == 0) pseq = ++self->_nextProbeSeq;
      sampled.probed = YES;
      sampled.stale = NO;
      sampled.probeSeq = pseq;
      self->_probeSnapshot = sampled;
      self->_probeSnapshotGen = dispatchGen;
    }
    os_unfair_lock_unlock(&self->_lock);
  });
}

- (void)scheduleProbe {
  os_unfair_lock_lock(&_lock);
  [self _scheduleProbeLocked];
  os_unfair_lock_unlock(&_lock);
}

- (void)invalidateAndScheduleProbe {
  os_unfair_lock_lock(&_lock);
  if (_probe && _queue) {
    _probeGeneration++;
    [self _scheduleProbeLocked];
  }
  os_unfair_lock_unlock(&_lock);
}

- (MBIosPasteboardProbe)probeSnapshot {
  os_unfair_lock_lock(&_lock);
  MBIosPasteboardProbe snap = _probeSnapshot;
  BOOL stale = (_probeSnapshotGen < _probeGeneration);
  os_unfair_lock_unlock(&_lock);
  snap.stale = stale;
  return snap;
}

- (int32_t)enqueue:(MBIosPasteboardWrite *)write reqId:(int32_t)reqId {
  if (!write || !_apply || !_queue) return 0;
  MBIosPasteboardApplyBlock apply = _apply;
  MBIosPasteboardCompleteBlock complete = _complete;
  // Submit to the serial queue inside the same lock that assigns _pendingSeq / _pending so
  // concurrent callers can never invert FIFO execution order relative to the pending shadow.
  // dispatch_async only enqueues onto the queue and never runs the block inline.
  os_unfair_lock_lock(&_lock);
  uint64_t seq = ++_nextSeq;
  if (seq == 0) seq = ++_nextSeq;
  _pendingSeq = seq;
  _pending = write;
  dispatch_async(_queue, ^{
    os_unfair_lock_lock(&self->_lock);
    uint64_t writeStartGen = self->_probeGeneration;
    os_unfair_lock_unlock(&self->_lock);

    BOOL ok = NO;
    if (!mb_ios_pasteboard_shadow_expired(write)) {
      @autoreleasepool {
        ok = apply(write);
      }
    }
    MBIosPasteboardProbe appliedSnap = {0};
    double expDelay = 0.0;
    BOOL hasExp = (write.expirationDate != nil);
    BOOL expiredNow = NO;
    if (ok) {
      appliedSnap.probed = YES;
      appliedSnap.stale = NO;
      appliedSnap.hasStrings = (mb_ios_pasteboard_shadow_strings(write) != nil);
      appliedSnap.hasImages = (mb_ios_pasteboard_shadow_image_data(write) != nil);
      appliedSnap.hasHtml = (mb_ios_pasteboard_shadow_html_data(write) != nil);
      if (hasExp) {
        expDelay = [write.expirationDate timeIntervalSinceNow];
        expiredNow = !(expDelay > 0.0);
      }
    }

    BOOL scheduleExpiryTimer = NO;
    os_unfair_lock_lock(&self->_lock);
    BOOL hasProbe = (self->_probe != nil && self->_queue != nil);
    if (self->_pendingSeq == seq) {
      self->_pendingSeq = 0;
      self->_pending = nil;
    }
    if (ok) {
      self->_lastWriteSeq = seq;
      if (self->_pendingSeq == 0 && self->_probeGeneration == writeStartGen) {
        if (!expiredNow) {
          uint64_t pseq = ++self->_nextProbeSeq;
          if (pseq == 0) pseq = ++self->_nextProbeSeq;
          appliedSnap.probeSeq = pseq;
          self->_probeSnapshot = appliedSnap;
          self->_probeSnapshotGen = writeStartGen;
        } else if (hasProbe) {
          self->_probeGeneration++;
          [self _scheduleProbeLocked];
        }
      }
      if (hasProbe && hasExp && isfinite(expDelay) && expDelay > 0.0 && expDelay < 86400.0 * 365.0) {
        scheduleExpiryTimer = YES;
      }
    } else if (self->_pendingSeq == 0 && hasProbe) {
      self->_probeGeneration++;
      [self _scheduleProbeLocked];
    }
    os_unfair_lock_unlock(&self->_lock);

    if (scheduleExpiryTimer) {
      __weak typeof(self) weakSelf = self;
      int64_t nsec = (int64_t)ceil(expDelay * (double)NSEC_PER_SEC);
      if (nsec < 1) nsec = 1;
      dispatch_after(dispatch_time(DISPATCH_TIME_NOW, nsec),
                     dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                       MBIosPasteboardQueue *strongSelf = weakSelf;
                       if (!strongSelf) return;
                       os_unfair_lock_lock(&strongSelf->_lock);
                       if (strongSelf->_probe && strongSelf->_queue &&
                           strongSelf->_lastWriteSeq == seq) {
                         strongSelf->_probeGeneration++;
                         [strongSelf _scheduleProbeLocked];
                       }
                       os_unfair_lock_unlock(&strongSelf->_lock);
                     });
    }
    if (reqId > 0 && complete) {
      complete(reqId, ok);
    }
  });
  os_unfair_lock_unlock(&_lock);
  return 1;
}

- (BOOL)copyPendingWrite:(MBIosPasteboardWrite **)outWrite {
  os_unfair_lock_lock(&_lock);
  MBIosPasteboardWrite *pending = _pending;
  BOOL hasPending = (_pendingSeq != 0 && pending != nil);
  os_unfair_lock_unlock(&_lock);
  if (!hasPending) {
    if (outWrite) *outWrite = nil;
    return NO;
  }
  if (outWrite) *outWrite = pending;
  return YES;
}

- (void)waitUntilDrained {
  if (_queue) dispatch_sync(_queue, ^{});
}

@end

static inline BOOL mb_ios_pasteboard_can_decode_image(NSData *raw) {
  if (!raw || raw.length == 0) return NO;
  CGImageSourceRef src = CGImageSourceCreateWithData((__bridge CFDataRef)raw, NULL);
  if (!src) return NO;
  BOOL ok = NO;
  if (CGImageSourceGetCount(src) > 0) {
    NSDictionary *props = CFBridgingRelease(CGImageSourceCopyPropertiesAtIndex(src, 0, NULL));
    double w = [props[(__bridge NSString *)kCGImagePropertyPixelWidth] doubleValue];
    double h = [props[(__bridge NSString *)kCGImagePropertyPixelHeight] doubleValue];
    if (isfinite(w) && isfinite(h) && w > 0.0 && h > 0.0) {
      CGImageRef img = CGImageSourceCreateImageAtIndex(src, 0, NULL);
      if (img) {
        ok = YES;
        CGImageRelease(img);
      }
    }
  }
  CFRelease(src);
  return ok;
}

static inline MBIosPasteboardWrite *mb_ios_pasteboard_write_string(NSString *text) {
  if (!text) return nil;
  MBIosPasteboardWrite *w = [MBIosPasteboardWrite new];
  w.kind = MBIosPasteboardWriteString;
  w.text = text;
  return w;
}

static inline MBIosPasteboardWrite *mb_ios_pasteboard_write_html(NSString *text, NSString *html) {
  BOOL has_text = text && text.length > 0;
  BOOL has_html = html && html.length > 0;
  if (!has_text && !has_html) return nil;
  NSMutableDictionary<NSString *, id> *item = [NSMutableDictionary dictionaryWithCapacity:2];
  NSString *text_copy = has_text ? [text copy] : nil;
  if (text_copy) item[@"public.utf8-plain-text"] = text_copy;
  if (has_html) {
    // (as UTF-8 bytes: other apps read public.html as data, and a string there is not taken for HTML by all of them)
    NSString *page = [NSString stringWithFormat:@"<meta charset=\"utf-8\">%@", html];
    NSData *html_data = [page dataUsingEncoding:NSUTF8StringEncoding];
    if (!html_data) return nil;
    item[@"public.html"] = html_data;
  }
  MBIosPasteboardWrite *w = [MBIosPasteboardWrite new];
  w.kind = MBIosPasteboardWriteItems;
  w.text = text_copy;
  w.items = @[ [item copy] ];
  return w;
}

static inline MBIosPasteboardWrite *mb_ios_pasteboard_write_image(NSData *rawData) {
  if (!rawData || rawData.length == 0) return nil;
  NSData *raw_copy = [rawData copy];
  if (!mb_ios_pasteboard_can_decode_image(raw_copy)) return nil;
#if TARGET_OS_IPHONE
  UIImage *img = [UIImage imageWithData:raw_copy];
  if (!img) return nil;
#else
  id img = nil;
#endif
  MBIosPasteboardWrite *w = [MBIosPasteboardWrite new];
  w.kind = MBIosPasteboardWriteImage;
  w.image = img;
  w.imageData = raw_copy;
  return w;
}

static inline MBIosPasteboardWrite *mb_ios_pasteboard_write_png_item(NSData *pngData) {
  if (!pngData || pngData.length == 0) return nil;
  NSData *png_copy = [pngData copy];
  MBIosPasteboardWrite *w = [MBIosPasteboardWrite new];
  w.kind = MBIosPasteboardWriteItems;
  w.items = @[ @{@"public.png" : png_copy} ];
  w.imageData = png_copy;
  return w;
}

static inline MBIosPasteboardWrite *mb_ios_pasteboard_write_secret(NSString *text, double clear_ms,
                                                                   NSString *plainTextUTI,
                                                                   NSString *localOnlyOption,
                                                                   NSString *expirationOption) {
  if (!text || !plainTextUTI.length || !localOnlyOption.length || !expirationOption.length) return nil;
  NSString *text_copy = [text copy];
  NSDate *exp = (isfinite(clear_ms) && clear_ms > 0.0) ? [NSDate dateWithTimeIntervalSinceNow:clear_ms / 1000.0] : nil;
  NSMutableDictionary<NSString *, id> *opts = [@{localOnlyOption : @YES} mutableCopy];
  if (exp) opts[expirationOption] = exp;
  MBIosPasteboardWrite *w = [MBIosPasteboardWrite new];
  w.kind = MBIosPasteboardWriteSecretItems;
  w.text = text_copy;
  w.items = @[ @{plainTextUTI : text_copy} ];
  w.options = opts;
  w.expirationDate = exp;
  return w;
}

static inline NSString *mb_ios_pasteboard_shadow_strings(MBIosPasteboardWrite *pending) {
  if (!pending || mb_ios_pasteboard_shadow_expired(pending)) return nil;
  return pending.text.length > 0 ? pending.text : nil;
}

static inline NSData *mb_ios_pasteboard_shadow_image_data(MBIosPasteboardWrite *pending) {
  if (!pending || mb_ios_pasteboard_shadow_expired(pending)) return nil;
  return pending.imageData.length > 0 ? pending.imageData : nil;
}

static inline NSData *mb_ios_pasteboard_shadow_html_data(MBIosPasteboardWrite *pending) {
  if (!pending || mb_ios_pasteboard_shadow_expired(pending)) return nil;
  NSData *html = pending.items.firstObject[@"public.html"];
  return html.length > 0 ? html : nil;
}

static inline BOOL mb_ios_pasteboard_shadow_has_pasteable(MBIosPasteboardWrite *pending) {
  return mb_ios_pasteboard_shadow_strings(pending) != nil || mb_ios_pasteboard_shadow_image_data(pending) != nil;
}

#if TARGET_OS_IPHONE
static inline BOOL mb_ios_pasteboard_apply(MBIosPasteboardWrite *write) {
  if (!write) return NO;
  @try {
    UIPasteboard *pb = UIPasteboard.generalPasteboard;
    if (!pb || mb_ios_pasteboard_shadow_expired(write)) return NO;
    switch (write.kind) {
      case MBIosPasteboardWriteString:
        pb.string = write.text;
        break;
      case MBIosPasteboardWriteItems:
        pb.items = write.items;
        break;
      case MBIosPasteboardWriteImage: {
        UIImage *img = (UIImage *)write.image;
        if (!img) return NO;
        pb.image = img;
        break;
      }
      case MBIosPasteboardWriteSecretItems:
        [pb setItems:write.items options:write.options];
        break;
      default:
        return NO;
    }
    return YES;
  } @catch (NSException *exc) {
    (void)exc;
    return NO;
  }
}

static inline BOOL mb_ios_pasteboard_probe(MBIosPasteboardProbe *outProbe) {
  if (!outProbe) return NO;
  @try {
    UIPasteboard *pb = UIPasteboard.generalPasteboard;
    if (!pb) return NO;
    outProbe->hasStrings = pb.hasStrings;
    outProbe->hasImages = pb.hasImages;
    outProbe->hasHtml = [pb containsPasteboardTypes:@[ @"public.html" ]];
    outProbe->probed = YES;
    outProbe->stale = NO;
    outProbe->probeSeq = 0;
    return YES;
  } @catch (NSException *exc) {
    (void)exc;
    return NO;
  }
}

static inline MBIosPasteboardQueue *mb_ios_pasteboard_shared(void) {
  static MBIosPasteboardQueue *shared;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    shared = [[MBIosPasteboardQueue alloc]
        initWithLabel:"dev.invar.pasteboard"
                apply:^BOOL(MBIosPasteboardWrite *write) {
                  return mb_ios_pasteboard_apply(write);
                }
                probe:^BOOL(MBIosPasteboardProbe *outProbe) {
                  return mb_ios_pasteboard_probe(outProbe);
                }
             complete:^(int32_t reqId, BOOL ok) {
               dispatch_async(dispatch_get_main_queue(), ^{
                 mb_host_outside(MB_OUTSIDE_CLIP_WRITE, reqId, ok ? 1 : 0);
               });
             }];
  });
  return shared;
}
#endif

#endif
