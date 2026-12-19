// packages/host/native/ios_push_hook.h tests: the weak mb_core_pushed_info default forwards the notification's
// string fields to mb_core_pushed; an app's strong mb_core_pushed_info replaces it and sees the whole dictionary.
//   cc -Wall -Werror -fobjc-arc -Ipackages/host/native packages/host/tests/ios_push_hook_test.m -framework Foundation \
//     -o target/ios_push_hook_test && target/ios_push_hook_test
//   cc -Wall -Werror -fobjc-arc -DMB_PUSH_OVERRIDE_TU -Ipackages/host/native -c packages/host/tests/ios_push_hook_test.m \
//     -o target/ios_push_hook_override.o
//   cc -Wall -Werror -fobjc-arc -DMB_PUSH_EXPECT_OVERRIDE -Ipackages/host/native packages/host/tests/ios_push_hook_test.m \
//     target/ios_push_hook_override.o -framework Foundation -o target/ios_push_hook_override_test \
//     && target/ios_push_hook_override_test
#import <Foundation/Foundation.h>
#include <stdio.h>

// What the hooks saw, shared with the override translation unit.
extern int pushed_calls, info_calls;
extern NSDictionary *info_seen;

#ifdef MB_PUSH_OVERRIDE_TU
// An embedding app's strong override, in its own translation unit as an app's would be.
void mb_core_pushed_info(NSDictionary *info, double away, void (^finish)(BOOL brought)) {
  (void)away;
  info_calls++;
  info_seen = info;
  finish([info[@"kind"] isEqualToString:@"reply"]);
}
#else
#import "ios_push_hook.h"

int pushed_calls, info_calls;
NSDictionary *info_seen;
static NSString *seen_workspace, *seen_station, *seen_session, *seen_seq;
static double seen_away;

void mb_core_pushed(NSString *workspace, NSString *station, NSString *session, NSString *seq, double away,
                    void (^finish)(BOOL brought)) {
  pushed_calls++;
  seen_workspace = workspace, seen_station = station, seen_session = session, seen_seq = seq, seen_away = away;
  finish([seq isEqualToString:@"7"]);
}

static int failed;
#define CHECK(c, ...)                                                 \
  do {                                                                \
    if (!(c)) {                                                       \
      failed++;                                                       \
      fprintf(stderr, "%s:%d: failed: %s: ", __FILE__, __LINE__, #c); \
      fprintf(stderr, __VA_ARGS__);                                   \
      fprintf(stderr, "\n");                                          \
    }                                                                 \
  } while (0)

static void reset(void) {
  pushed_calls = info_calls = 0;
  info_seen = nil;
  seen_workspace = seen_station = seen_session = seen_seq = nil;
  seen_away = 0;
}

// Calls the hook the way the app delegate does; returns how often finish ran and what it said last.
static int push(NSDictionary *info, double away, BOOL *brought) {
  __block int finished = 0;
  __block BOOL said = NO;
  mb_core_pushed_info(info, away, ^(BOOL b) {
    finished++;
    said = b;
  });
  *brought = said;
  return finished;
}

static NSDictionary *notice(id seq) {
  NSMutableDictionary *d = [@{
    @"type" : @"notice",
    @"workspace" : @"w1",
    @"station" : @"s1",
    @"session" : @"c1",
    @"at" : @1700000000,
    @"kind" : @"reply",
  } mutableCopy];
  if (seq) d[@"seq"] = seq;
  return d;
}

#ifndef MB_PUSH_EXPECT_OVERRIDE
static void test_weak_default_forwards_fields(void) {
  reset();
  BOOL brought = NO;
  int finished = push(notice(@"7"), 1234.5, &brought);
  CHECK(pushed_calls == 1, "mb_core_pushed called once, got %d", pushed_calls);
  CHECK([seen_workspace isEqualToString:@"w1"] && [seen_station isEqualToString:@"s1"] &&
            [seen_session isEqualToString:@"c1"] && [seen_seq isEqualToString:@"7"],
        "fields forwarded as given");
  CHECK(seen_away == 1234.5, "away forwarded, got %f", seen_away);
  CHECK(finished == 1 && brought, "finish(YES) reaches the caller once");

  reset();
  finished = push(notice(@"8"), -1, &brought);
  CHECK(finished == 1 && !brought, "finish(NO) reaches the caller once");
  CHECK(seen_away == -1, "never-foregrounded away forwarded, got %f", seen_away);
}

static void test_weak_default_drops_non_strings(void) {
  reset();
  BOOL brought = YES;
  int finished = push(notice(@7), 0, &brought);
  CHECK(pushed_calls == 1 && seen_seq == nil, "a non-string seq forwards as nil");
  CHECK([seen_session isEqualToString:@"c1"], "other fields unaffected");
  CHECK(finished == 1 && !brought, "finish(NO) for the mock's unknown seq");

  reset();
  push(@{@"workspace" : @1, @"station" : @[ @"s" ], @"session" : @{}, @"seq" : NSNull.null}, 0, &brought);
  CHECK(pushed_calls == 1 && !seen_workspace && !seen_station && !seen_session && !seen_seq,
        "every non-string field forwards as nil");

  reset();
  push(notice(nil), 0, &brought);
  CHECK(pushed_calls == 1 && seen_seq == nil, "a missing seq forwards as nil");
}

#else
static void test_override_sees_full_dictionary(void) {
  reset();
  NSDictionary *info = notice(@"7");
  BOOL brought = NO;
  int finished = push(info, 10, &brought);
  CHECK(info_calls == 1, "the app's mb_core_pushed_info called once, got %d", info_calls);
  CHECK(pushed_calls == 0, "mb_core_pushed not called under an override, got %d", pushed_calls);
  CHECK(info_seen == info, "the very dictionary passed through");
  CHECK([info_seen[@"at"] isEqual:@1700000000] && [info_seen[@"kind"] isEqualToString:@"reply"],
        "extended fields visible");
  CHECK(finished == 1 && brought, "override's finish(YES) reaches the caller once");

  reset();
  NSMutableDictionary *other = [notice(@"7") mutableCopy];
  other[@"kind"] = @"status";
  finished = push(other, 10, &brought);
  CHECK(finished == 1 && !brought && pushed_calls == 0, "override's finish(NO) reaches the caller once");
}
#endif

int main(void) {
  @autoreleasepool {
#ifdef MB_PUSH_EXPECT_OVERRIDE
    test_override_sees_full_dictionary();
    const char *name = "ios_push_hook_override_test";
#else
    test_weak_default_forwards_fields();
    test_weak_default_drops_non_strings();
    const char *name = "ios_push_hook_test";
#endif
    if (failed) {
      fprintf(stderr, "%s: %d check(s) failed\n", name, failed);
      return 1;
    }
    printf("%s: all checks passed\n", name);
  }
  return 0;
}
#endif
