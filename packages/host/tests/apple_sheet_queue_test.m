// apple_sheet_queue.h against a screen of its own, which does as UIKit was seen to (iOS 27.0): a sheet asked for takes
// a while to come up, another asked for meanwhile is refused, and the one asking is told so only later; one answered or
// closed takes a while to go, and then nobody is told. The clock is the test's: nothing here waits.
//   cc -Wall -Wextra -Werror -fobjc-arc -Ipackages/host/native packages/host/tests/apple_sheet_queue_test.m \
//     -framework Foundation -o target/apple_sheet_queue_test && target/apple_sheet_queue_test
#import <Foundation/Foundation.h>
#include <stdio.h>
#include "apple_sheet_queue.h"

static int failed;
#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed = 1;                                                     \
    }                                                                 \
  } while (0)

// ---- the clock: what is to be run, and when (ns) ----

static uint64_t now;
static NSMutableArray<NSArray *> *due;
static uint64_t ns(double s) { return (uint64_t)llround(s * 1e9); }
static uint64_t when(NSArray *d) { return [d[0] unsignedLongLongValue]; }
static void after(uint64_t wait, dispatch_block_t b) { [due addObject:@[ @(now + wait), [b copy] ]]; }
static void pass(double s) {
  uint64_t until = now + ns(s);
  for (;;) {
    NSArray *first = nil;
    for (NSArray *d in due)
      if (when(d) <= until && (!first || when(d) < when(first))) first = d;
    if (!first) break;
    [due removeObjectIdenticalTo:first];
    now = MAX(now, when(first));
    ((dispatch_block_t)first[1])();
  }
  now = until;
}
// the main queue is busy with something else: what is due waits
static void busy(double s) { now += ns(s); }

// ---- the screen, and those that ask for it ----

static MBSheetQueue *q;
static NSString *coming, *up;     // the sheet on its way (someone else's: "other"), and the one on the screen
static BOOL moving;               // something else is coming or going, for all to see
static double told, late;         // how long until one is told it is refused, and how late a timer runs (s)
static NSMutableSet *unwanted;    // let go of by the app
static NSMutableArray *log_;      // what was asked for (?), refused (!), shown, off the screen (-) and given up (x)
static void say(NSString *what, NSString *one) { [log_ addObject:[what stringByAppendingString:one]]; }
static NSString *said(void) {
  NSString *s = [log_ componentsJoinedByString:@" "];
  [log_ removeAllObjects];
  return s;
}

static void come(NSString *one, double takes) {
  coming = one;
  after(ns(takes), ^{
    if (![coming isEqualToString:one]) return;
    coming = nil;
    up = one;
    say(@"", one);
    [q shown:one];
  });
}
static MBSheetResult show(NSString *one) {
  if ([unwanted containsObject:one]) return MBSheetNever;
  if (moving) return MBSheetNotNow;
  say(@"?", one);
  if (coming || up) {
    after(ns(told), ^{
      say(@"!", one);
      [q refused:one];
    });
    return MBSheetAsked;
  }
  come(one, 0.5);
  return MBSheetAsked;
}
// the sheet that is up goes: answered, or closed by the app. Nobody tells the queue
static void go(void) {
  moving = YES;
  after(ns(0.65), ^{
    moving = NO;
    up = nil;
  });
}

static void start(void) {
  now = ns(1000);
  due = [NSMutableArray new];
  log_ = [NSMutableArray new];
  unwanted = [NSMutableSet new];
  coming = up = nil;
  moving = NO;
  told = late = 0;
  q = [MBSheetQueue new];
  q.show = ^(NSString *one) { return show(one); };
  q.up = ^(NSString *one) { return [up isEqualToString:one]; };
  q.left = ^(NSString *one) { say(@"-", one); };
  q.giveUp = ^(NSString *one) { say(@"x", one); };
  q.clock = ^{ return now; };
  q.later = ^(uint64_t wait, dispatch_block_t next) { after(wait + ns(late), next); };
}

int main(void) {
  @autoreleasepool {
    // two in one turn, and a third while the first is up: one after another, in their order, none refused, each once
    // the one before has left the screen
    start();
    [q add:@"a"];
    [q add:@"b"];
    pass(0.5);
    CHECK([said() isEqual:@"?a a"]);
    [q add:@"c"];
    pass(10);
    CHECK([said() isEqual:@""]);
    go();
    pass(0.6);
    CHECK([said() isEqual:@""]);
    pass(0.7);
    CHECK([said() isEqual:@"-a ?b b"]);
    go();
    pass(1.3);
    CHECK([said() isEqual:@"-b ?c c"]);
    go();
    pass(5);
    CHECK([said() isEqual:@"-c"] && due.count == 0);
    // (and the queue as it began)
    [q add:@"d"];
    pass(0.5);
    CHECK([said() isEqual:@"?d d"]);

    // gone again by the time it is told to be up: its turn is over at once
    start();
    q.show = ^(NSString *one) {
      say(@"?", one);
      return MBSheetAsked;
    };
    [q add:@"a"];
    [q add:@"b"];
    [q shown:@"a"];
    CHECK([said() isEqual:@"?a -a ?b"] && due.count == 0);

    // let go of while it waits: never asked for, the others as they were. One whose sheet was asked for does not wait
    start();
    [q add:@"a"];
    [q add:@"b"];
    [q add:@"c"];
    CHECK([q drop:@"b"] && ![q drop:@"b"] && ![q drop:@"a"]);
    pass(0.5);
    CHECK(![q drop:@"a"]);
    go();
    pass(2);
    CHECK([said() isEqual:@"?a a -a ?c c"] && ![q drop:@"a"]);

    // someone else's sheet already on its way: refused, tried again, and shown once that one is gone
    start();
    come(@"other", 1.7);
    [q add:@"a"];
    [q add:@"b"];
    pass(1.6);
    CHECK([said() isEqual:@"?a !a ?a !a ?a !a ?a !a ?a !a ?a !a ?a !a ?a !a ?a !a"]);
    coming = nil;
    pass(0.7);
    CHECK([said() isEqual:@"?a a"]);

    // let go of while refused: not asked for again (and one that waits behind it, before: no time of the first's lost)
    start();
    come(@"other", 9);
    [q add:@"a"];
    [q add:@"b"];
    CHECK([q drop:@"b"]);
    pass(0);
    CHECK([said() isEqual:@"?a !a"] && [q drop:@"a"]);
    pass(3);
    CHECK([said() isEqual:@""] && due.count == 1);  // (the other's)

    // let go of between being asked for and refused: given up, and the next one's turn at once
    start();
    come(@"other", 9);
    [q add:@"a"];
    [q add:@"b"];
    CHECK(![q drop:@"a"]);
    [unwanted addObject:@"a"];
    coming = nil;
    pass(0.2);
    CHECK([said() isEqual:@"?a !a xa ?b"]);

    // nothing can be shown: given up five seconds after its first try and no sooner, once, and the next has as long of
    // its own, a last try as they are over
    start();
    moving = YES;
    [q add:@"a"];
    // (more of them in one turn are no more tries of the first)
    for (int i = 0; i < 60; i++) [q add:@"b"];
    for (int i = 0; i < 59; i++) CHECK([q drop:@"b"]);
    pass(4.999);
    CHECK([said() isEqual:@""]);
    pass(0.001);
    CHECK([said() isEqual:@"xa"]);
    pass(4.999);
    CHECK([said() isEqual:@""]);
    moving = NO;
    pass(0.501);
    CHECK([said() isEqual:@"?b b"]);

    // the first let go of after three of them: the next has five of its own
    start();
    moving = YES;
    [q add:@"a"];
    [q add:@"b"];
    pass(3.1);
    CHECK([q drop:@"a"]);
    pass(5.099);
    CHECK([said() isEqual:@""]);
    pass(0.001);
    CHECK([said() isEqual:@"xb"] && due.count == 0);

    // so by the clock where the main queue is slow: what runs every 0.35 s runs last at 5.15 s
    start();
    moving = YES;
    late = 0.15;
    [q add:@"a"];
    [q add:@"b"];
    pass(5.149);
    CHECK([said() isEqual:@""]);
    pass(0.001);
    CHECK([said() isEqual:@"xa"]);
    pass(5.1);
    moving = NO;
    pass(0.55);
    CHECK([said() isEqual:@"?b b"]);

    // or stands still for ten seconds: tried once more, and only then given up
    start();
    moving = YES;
    [q add:@"a"];
    [q add:@"b"];
    pass(0.3);
    busy(10);
    pass(0);
    CHECK([said() isEqual:@"xa"]);
    busy(10);
    moving = NO;
    pass(0);
    CHECK([said() isEqual:@"?b"]);

    // refused, and told so only when the five are over: given up then
    start();
    come(@"other", 20);
    told = 3;
    [q add:@"a"];
    pass(6.199);
    CHECK([said() isEqual:@"?a !a ?a"]);
    pass(0.001);
    CHECK([said() isEqual:@"!a xa"] && due.count == 1);

    // told twice, or of one that is not the one asked for: nothing changes
    start();
    [q add:@"b"];
    pass(1);
    CHECK([said() isEqual:@"?b b"]);
    [q refused:@"a"];
    [q shown:@"a"];
    [q shown:@"b"];
    [q add:@"c"];
    pass(3);
    CHECK([said() isEqual:@""]);
    go();
    pass(2);
    CHECK([said() isEqual:@"-b ?c c"]);
    [q shown:@"b"];
    [q refused:@"b"];
    [q add:@"d"];
    pass(3);
    CHECK([said() isEqual:@""]);

    // another asked for from within the giving up (an app that keeps it again as it hears it failed)
    start();
    moving = YES;
    __block BOOL again = YES;
    q.giveUp = ^(NSString *one) {
      say(@"x", one);
      if (again) [q add:@"a2"];
      again = NO;
    };
    [q add:@"a"];
    pass(5);
    CHECK([said() isEqual:@"xa"]);
    pass(5);
    CHECK([said() isEqual:@"xa2"] && due.count == 0);

    // the clock and the timer it has of its own: what is to run in 40 ms runs no sooner, and after what is due in 30
    q = [MBSheetQueue new];
    uint64_t began = q.clock();
    __block uint64_t ran = 0;
    __block BOOL before = NO;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)ns(0.03)), dispatch_get_main_queue(), ^{ before = !ran; });
    q.later(ns(0.04), ^{
      ran = q.clock();
      dispatch_async(dispatch_get_main_queue(), ^{ CFRunLoopStop(CFRunLoopGetMain()); });
    });
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 20, false);
    CHECK(ran >= began + ns(0.04) && before);
  }
  if (!failed) printf("apple_sheet_queue_test: OK\n");
  return failed;
}
