// Files kept faster than they can be asked about, end to end on a simulator (scripts/test-ios-keep.sh): the real host
// (libinvar_host_ios.a as it is built by default, so that Photos has the Files sheet ask as well) handed files as an
// app hands them (mb_host_keep_*), and UIKit's own Files sheets over it, dismissed and their delegate told as UIKit
// does it when the person answers (what is drawn in one is another process's). Whatever comes in the way, and whoever
// else holds a sheet's controller, one is asked about at a time, each in its turn; each hears how it ended; and no part
// file stays. No screenshot: the lines it prints are the evidence, `KEEP PASS` last as it exits 0.
#import <UIKit/UIKit.h>
#import <objc/runtime.h>
#include <stdio.h>
#include "apple.h"
#include "moonbit.h"

void mb_host_run(moonbit_string_t title, mb_frame_fn frame, mb_pointer_fn pointer, mb_wheel_fn wheel, mb_key_fn key,
                 mb_text_fn text);
void mb_host_exit(int32_t code);
int32_t mb_host_keep_begin(moonbit_string_t name, moonbit_string_t mime, int32_t way);
int32_t mb_host_keep_append(int32_t kid, moonbit_bytes_t data);
void mb_host_keep_finish(int32_t kid);
int32_t mb_host_keep_state(int32_t kid);
void mb_host_keep_end(int32_t kid);

static moonbit_string_t mstr(NSString *s) {
  moonbit_string_t m = moonbit_make_string_raw((int32_t)s.length);
  [s getCharacters:(unichar *)m range:NSMakeRange(0, s.length)];
  return m;
}
static void on_text(int32_t wid, int32_t kind, moonbit_string_t s, int32_t a, int32_t b) {
  (void)wid, (void)kind, (void)s, (void)a, (void)b;
}
static void on_key(int32_t wid, int32_t code, int32_t mods) { (void)wid, (void)code, (void)mods; }
static void on_pointer(int32_t wid, int32_t k, double x, double y, int32_t id) {
  (void)wid, (void)k, (void)x, (void)y, (void)id;
}
static void on_wheel(int32_t wid, double a, double b, double c, double d, int32_t e) {
  (void)wid, (void)a, (void)b, (void)c, (void)d, (void)e;
}

static void after(double ms, dispatch_block_t b) {
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(ms * 1e6)), dispatch_get_main_queue(), b);
}

// ---- the app's side: files kept by name, let go of by name ----

enum { DOWNLOADS = 1, CHOOSE, PHOTOS };  // keep.pion's ways
static NSMutableDictionary<NSString *, NSNumber *> *kept;

static void keep(NSString *name, int32_t way) {
  moonbit_bytes_t data = moonbit_make_bytes(8, 42);
  int32_t k = mb_host_keep_begin(mstr(name), mstr(@""), way);
  mb_host_keep_append(k, data);
  mb_host_keep_finish(k);
  @synchronized(kept) {
    kept[name] = @(k);
  }
}
static void let_go(NSString *name) {
  @synchronized(kept) {
    mb_host_keep_end(kept[name].intValue);
    [kept removeObjectForKey:name];
  }
}

// ---- the person's side: the sheet on the screen, answered ----

static UIViewController *root(void) {
  for (UIScene *sc in UIApplication.sharedApplication.connectedScenes)
    if ([sc isKindOfClass:UIWindowScene.class])
      for (UIWindow *w in ((UIWindowScene *)sc).windows)
        if (w.isKeyWindow) return w.rootViewController;
  return nil;
}
// (one that keeps a file: its delegate has the keep)
static UIDocumentPickerViewController *sheet(void) {
  UIViewController *v = root();
  while (v.presentedViewController) v = v.presentedViewController;
  if (![v isKindOfClass:UIDocumentPickerViewController.class] || v.isBeingPresented || v.isBeingDismissed) return nil;
  UIDocumentPickerViewController *c = (UIDocumentPickerViewController *)v;
  return [c.delegate respondsToSelector:NSSelectorFromString(@"keep")] ? c : nil;
}
static void say_picked(UIDocumentPickerViewController *c) {
  [c.delegate documentPicker:c didPickDocumentsAtURLs:@[ [NSURL fileURLWithPath:@"/there/picked"] ]];
}
// (the delegate is told once the sheet has gone, as seen on iOS 27.0)
static void pick(void) {
  UIDocumentPickerViewController *c = sheet();
  [c dismissViewControllerAnimated:YES completion:^{ say_picked(c); }];
}
// (and here before it goes: UIKit promises neither)
static void call_off(void) {
  UIDocumentPickerViewController *c = sheet();
  [c.delegate documentPickerWasCancelled:c];
  [c dismissViewControllerAnimated:YES completion:nil];
}

// A Files sheet the host knows nothing of. No controller says that it is on its way (UIKit waits for what draws it),
// and any other asked for meanwhile is refused.
static void others(void) {
  NSURL *u = [NSURL fileURLWithPath:[NSTemporaryDirectory() stringByAppendingPathComponent:@"other"]];
  [NSData.data writeToURL:u atomically:YES];
  [root() presentViewController:[[UIDocumentPickerViewController alloc] initForExportingURLs:@[ u ] asCopy:YES]
                       animated:YES
                     completion:nil];
}

// A screen that shows nothing more: a controller whose coming never ends, until it is told to.
@interface Slow : UIViewController <UIViewControllerTransitioningDelegate, UIViewControllerAnimatedTransitioning>
@property(nonatomic, strong) id<UIViewControllerContextTransitioning> coming;
@end
@implementation Slow
- (id<UIViewControllerAnimatedTransitioning>)animationControllerForPresentedController:(UIViewController *)c
                                                                  presentingController:(UIViewController *)by
                                                                      sourceController:(UIViewController *)from {
  return self;
}
- (NSTimeInterval)transitionDuration:(id<UIViewControllerContextTransitioning>)c { return 0; }
- (void)animateTransition:(id<UIViewControllerContextTransitioning>)c {
  self.coming = c;
  [c.containerView addSubview:self.view];
}
@end
static Slow *slow;

// Something in the app that sees every controller asked to be shown and holds it for ever (an analytics library, say).
static NSMutableArray *held;
static void (*present)(UIViewController *, SEL, UIViewController *, BOOL, dispatch_block_t);
static void present_held(UIViewController *by, SEL s, UIViewController *c, BOOL animated, dispatch_block_t then) {
  [held addObject:c];
  present(by, s, c, animated, then);
}
static void hold_all(void) {
  Method m = class_getInstanceMethod(UIViewController.class, @selector(presentViewController:animated:completion:));
  held = [NSMutableArray new];
  present = (typeof(present))method_setImplementation(m, (IMP)present_held);
}

// ---- how it all stands, in words: the file asked about; each keep not let go of; the part files ----

static NSString *stands(void) {
  NSString *asked = [(id)sheet().delegate valueForKeyPath:@"keep.name"];
  NSMutableArray *said = [NSMutableArray arrayWithObject:asked ? [@"asks " stringByAppendingString:asked] : @"-"];
  @synchronized(kept) {
    for (NSString *n in [kept.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
      int32_t s = mb_host_keep_state(kept[n].intValue);
      const char *how = s == 0 ? "waits" : s == 1 ? "kept" : s == 2 ? "off" : "failed";
      [said addObject:[NSString stringWithFormat:@"%@ %s", n, how]];
    }
  }
  NSString *dir = [NSTemporaryDirectory() stringByAppendingPathComponent:@"invar-keeping"];
  NSMutableArray *parts = [NSMutableArray new];
  for (NSString *p in [NSFileManager.defaultManager subpathsAtPath:dir])
    if (p.pathComponents.count == 2) [parts addObject:p.lastPathComponent];
  [parts sortUsingSelector:@selector(compare:)];
  [said addObject:parts.count ? [@"files " stringByAppendingString:[parts componentsJoinedByString:@" "]] : @"-"];
  return [said componentsJoinedByString:@", "];
}

// ---- the steps, one after another ----

// (`steps`: what is done in words, the doing, and how it all stands then: within 15 s, or at once where the step says
// so, and still 700 ms later)
static void step(NSArray *steps, NSUInteger i);
static void look(NSArray *steps, NSUInteger i, int ms, int held) {
  NSString *now = stands(), *want = steps[i][2];
  held = [now isEqual:want] ? held + 50 : 0;
  BOOL late = !held && (ms >= 15000 || [steps[i] count] == 4);
  if (held <= 700 && !late) {
    after(50, ^{ look(steps, i, ms + 50, held); });
    return;
  }
  fprintf(stderr, "KEEP %s%s: %s\n", held ? "" : "FAIL ", [steps[i][0] UTF8String], now.UTF8String);
  if (held) {
    step(steps, i + 1);
    return;
  }
  // (nothing after it would mean anything)
  fprintf(stderr, "KEEP FAIL: to stand as: %s\n", want.UTF8String);
  mb_host_exit(1);
}
static void step(NSArray *steps, NSUInteger i) {
  if (i == steps.count) {
    fprintf(stderr, "KEEP PASS\n");
    mb_host_exit(0);
    return;
  }
  ((dispatch_block_t)steps[i][1])();
  look(steps, i, 0, 0);
}

static void run(void) {
  dispatch_block_t called_off = ^{ call_off(); }, picked = ^{ pick(); };
  dispatch_block_t close = ^{ [root() dismissViewControllerAnimated:YES completion:nil]; };
  void (^begin)(NSArray *, int32_t) = ^(NSArray<NSString *> *names, int32_t way) {
    [kept removeAllObjects];
    for (NSString *n in names) keep(n, way);
  };
  UIViewController *over = [UIViewController new];
  over.modalPresentationStyle = UIModalPresentationFullScreen;
  step(@[
    @[ @"two in one frame", ^{ begin(@[ @"a", @"b" ], PHOTOS); }, @"asks a, a waits, b waits, files a b" ],
    @[ @"the first called off", called_off, @"asks b, a off, b waits, files b" ],
    @[ @"the second picked", picked, @"-, a off, b kept, -" ],

    @[ @"one of each way", ^{ begin(@[ @"a" ], DOWNLOADS); keep(@"b", CHOOSE); keep(@"c", PHOTOS); },
       @"asks a, a waits, b waits, c waits, files a b c" ],
    @[ @"picked", picked, @"asks b, a kept, b waits, c waits, files b c" ],
    @[ @"another while one is asked about", ^{ keep(@"d", CHOOSE); },
       @"asks b, a kept, b waits, c waits, d waits, files b c d" ],
    @[ @"one that waits let go of", ^{ let_go(@"c"); }, @"asks b, a kept, b waits, d waits, files b d", @"at once" ],
    @[ @"the one asked about let go of", ^{ let_go(@"b"); }, @"asks b, a kept, d waits, files b d" ],
    @[ @"and called off", called_off, @"asks d, a kept, d waits, files d" ],
    @[ @"its sheet closed by the app", close, @"-, a kept, d off, -" ],

    @[ @"two behind a Files sheet of the app's in one frame", ^{ others(); begin(@[ @"a", @"b" ], CHOOSE); },
       @"asks a, a waits, b waits, files a b" ],
    @[ @"all closed by the app", close, @"asks b, a off, b waits, files b" ],
    @[ @"picked", picked, @"-, a off, b kept, -" ],

    @[ @"two while nothing can be shown", ^{
        slow = [Slow new];
        slow.modalPresentationStyle = UIModalPresentationFullScreen;
        slow.transitioningDelegate = slow;
        [root() presentViewController:slow animated:YES completion:nil];
        begin(@[ @"a", @"b" ], PHOTOS);
      }, @"-, a waits, b waits, files a b" ],
    @[ @"for five seconds", ^{}, @"-, a failed, b waits, files b" ],
    @[ @"and then it can", ^{ [slow.coming completeTransition:YES]; }, @"asks b, a failed, b waits, files b" ],
    @[ @"called off", called_off, @"-, a failed, b off, -" ],
    @[ @"(the screen as it was)", close, @"-, a failed, b off, -" ],

    @[ @"kept and let go of on threads of the app's", ^{
        [kept removeAllObjects];
        keep(@"a", CHOOSE);
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
          dispatch_apply(20, DISPATCH_APPLY_AUTO, ^(size_t n) {
            NSString *name = [NSString stringWithFormat:@"b%zu", n];
            keep(name, CHOOSE);
            if (n) let_go(name);
          });
        });
      }, @"asks a, a waits, b0 waits, files a b0" ],
    @[ @"picked", picked, @"asks b0, a kept, b0 waits, files b0" ],
    @[ @"and picked", picked, @"-, a kept, b0 kept, -" ],

    @[ @"every controller held from now on: three behind a Files sheet of the app's", ^{
        hold_all();
        others();
        begin(@[ @"a", @"b", @"c" ], CHOOSE);
      }, @"asks a, a waits, b waits, c waits, files a b c" ],
    @[ @"a full screen of the app's over it", ^{ [sheet() presentViewController:over animated:NO completion:nil]; },
       @"-, a waits, b waits, c waits, files a b c" ],
    @[ @"and away again", ^{ [over dismissViewControllerAnimated:NO completion:nil]; },
       @"asks a, a waits, b waits, c waits, files a b c" ],
    @[ @"all closed by the app, and picked a second later", ^{
        UIDocumentPickerViewController *a = sheet();
        [root() dismissViewControllerAnimated:YES completion:^{ after(1000, ^{ say_picked(a); }); }];
      }, @"asks b, a kept, b waits, c waits, files b c" ],
    @[ @"let go of, and closed by the app", ^{ let_go(@"b"); close(); }, @"asks c, a kept, c waits, files c" ],
    @[ @"closed by the app", close, @"-, a kept, c off, -" ],
  ], 0);
}

static void frame(int32_t wid, double w, double h, double scale, double at) {
  (void)wid, (void)w, (void)h, (void)scale, (void)at;
  if (kept) return;
  // (in the app's first frame: nothing of the system's is up yet)
  kept = [NSMutableDictionary new];
  run();
}

int main(void) {
  mb_host_run(mstr(@"keep"), frame, on_pointer, on_wheel, on_key, on_text);
  return 0;
}
