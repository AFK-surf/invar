// Included by apple_views.m on macOS. The view holds each delegate until
// completion. Never wait on the main thread for a choice or a filesystem.
#import "download_target.h"

API_AVAILABLE(macos(11.3))
@interface MBBrowserDownload : NSObject <WKDownloadDelegate>
@property(nonatomic, weak) MBNative *owner;
@property(nonatomic) NSNumber *key;
@property(nonatomic) WKDownload *task;
@property(nonatomic) NSURLResponse *response;  // as its destination was asked for
@property(nonatomic, copy) void (^destination)(NSURL *);
@property(nonatomic) MBDownloadTarget *target;
@property(nonatomic) NSTimer *timer;
@property(nonatomic) int progress;
@property(nonatomic) BOOL asked, saving;
- (void)answer:(NSString *)save;
- (void)cancel;
@end

@implementation MBBrowserDownload
- (void)download:(WKDownload *)task decideDestinationUsingResponse:(NSURLResponse *)response
                 suggestedFilename:(NSString *)name completionHandler:(void (^)(NSURL *))done {
  const char *scheme = mb_dl_scheme((response.URL ?: task.originalRequest.URL).absoluteString.UTF8String);
  MBNative *v = self.owner;
  if (!scheme || !v || v.closed || v.downloads[self.key] != self || self.destination || self.saving) {
    done(nil);
    [self cancel];
    return;
  }
  self.asked = YES;
  self.response = response;
  self.destination = done;
  char clean[MB_DOWNLOAD_NAME_MAX + 1];
  mb_download_name_clean(name.UTF8String, clean, sizeof clean);
  [v say:@{@"download_ask":self.key, @"name":clean[0] ? @(clean) : @"download", @"scheme":@(scheme)}];
}

- (void)answer:(NSString *)save {
  if (!save) { [self cancel]; return; }
  if (self.saving || !self.destination) return;
  self.saving = YES;
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
    MBDownloadTarget *target = mb_dl_prepare(save.UTF8String);
    dispatch_async(dispatch_get_main_queue(), ^{
      MBNative *v = self.owner;
      if (!v || v.closed || v.downloads[self.key] != self) {
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ mb_dl_finish(target, 0); });
        return;
      }
      if (!target) {
        [v say:@{@"download_event":self.key, @"state":@"failed", @"reason":@"destination"}];
        [self finish:NO cancel:YES];
        return;
      }
      self.target = target;
      __weak MBBrowserDownload *weak = self;
      self.timer = [NSTimer scheduledTimerWithTimeInterval:0.1 repeats:YES block:^(NSTimer *timer) {
        MBBrowserDownload *x = weak;
        if (!x) { [timer invalidate]; return; }
        NSProgress *p = x.task.progress;
        int value = p.totalUnitCount > 0 ? (int)(1000 * p.fractionCompleted) : -1;
        if (x.progress == value) return;
        x.progress = value;
        [x.owner say:@{@"download_event":x.key, @"state":@"progress", @"progress":@(value)}];
      }];
      void (^done)(NSURL *) = self.destination;
      self.destination = nil;
      done([NSURL fileURLWithPath:@(target->path) isDirectory:NO]);
    });
  });
}

- (void)finish:(BOOL)publish cancel:(BOOL)cancel {
  MBNative *v = self.owner;
  NSNumber *key = self.key;
  if (v.downloads[key] != self) return;
  [v.downloads removeObjectForKey:key];
  [self.timer invalidate];
  WKDownload *task = self.task;
  task.delegate = nil;
  self.task = nil;
  MBDownloadTarget *target = self.target;
  self.target = NULL;
  self.owner = nil;
  if (self.destination) {
    self.destination(nil);
    self.destination = nil;
  }
  if (cancel) {
    if (!target) { [task cancel:nil]; return; }
    // The cancel callback and deadline share only the target, never the
    // view or its delegate. Consume it once on the main queue.
    __block MBDownloadTarget *pending = target;
    void (^cleanup)(void) = ^{
      MBDownloadTarget *t = pending;
      if (!t) return;
      pending = NULL;
      dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ mb_dl_finish(t, 0); });
    };
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), dispatch_get_main_queue(), cleanup);
    [task cancel:^(NSData *data) { (void)data; dispatch_async(dispatch_get_main_queue(), cleanup); }];
    return;
  }
  if (!self.asked) return;
  __weak MBNative *owner = v;
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
    BOOL ok = mb_dl_finish(target, publish);
    dispatch_async(dispatch_get_main_queue(), ^{
      MBNative *view = owner;
      if (view && !view.closed)
        [view say:@{@"download_event":key, @"state":ok ? @"completed" : @"failed",
                    @"reason":publish ? @"destination" : @"transfer"}];
    });
  });
}

- (void)cancel {
  MBNative *v = self.owner;
  if (self.asked && v && !v.closed && v.downloads[self.key] == self)
    [v say:@{@"download_event":self.key, @"state":@"cancelled"}];
  [self finish:NO cancel:YES];
}
- (void)downloadDidFinish:(WKDownload *)task { [self finish:YES cancel:NO]; }
- (void)download:(WKDownload *)task didFailWithError:(NSError *)error resumeData:(NSData *)data {
  [self finish:NO cancel:NO];
}
@end

API_AVAILABLE(macos(11.3))
static BOOL mb_start_download(MBNative *v, WKDownload *task) {
  if (!v.downloads || v.closed || v.downloads.count >= 16 || v.downloadSeq == INT_MAX) return NO;
  MBBrowserDownload *x = [MBBrowserDownload new];
  x.key = @(++v.downloadSeq);
  x.owner = v;
  x.task = task;
  v.downloads[x.key] = x;
  task.delegate = x;
  return YES;
}
