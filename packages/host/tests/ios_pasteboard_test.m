// packages/host/native/ios_pasteboard.h tests: synchronous validation (including real ImageIO
// rejection of invalid/truncated/corrupt image bytes and negative/NaN/±Inf clear_ms), non-blocking
// enqueue, strict FIFO serial execution at QOS_CLASS_USER_INITIATED, input immutability, pending-write
// shadow visibility (no regression while earlier writes drain), async completion callbacks (success,
// failure, fire-and-forget), expired-secret skipping on the worker, and multi-thread submission order.
//   cc -Wall -Wextra -Werror -fobjc-arc -Ipackages/host/native packages/host/tests/ios_pasteboard_test.m \
//     -framework Foundation -framework ImageIO -framework CoreGraphics -o target/ios_pasteboard_test && target/ios_pasteboard_test
#import <Foundation/Foundation.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#import "ios_pasteboard.h"

static _Atomic int failed;
#define CHECK(c, ...)                                                 \
  do {                                                                \
    if (!(c)) {                                                       \
      atomic_fetch_add(&failed, 1);                                   \
      fprintf(stderr, "%s:%d: failed: %s: ", __FILE__, __LINE__, #c); \
      fprintf(stderr, __VA_ARGS__);                                   \
      fprintf(stderr, "\n");                                          \
    }                                                                 \
  } while (0)

static NSString *const kPlainUTI = @"public.utf8-plain-text";
static NSString *const kLocalOnlyOpt = @"test.localOnly";
static NSString *const kExpirationOpt = @"test.expirationDate";

static NSData *valid_1x1_png(void) {
  static const uint8_t bytes[69] = {
      0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48,
      0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x00, 0x00,
      0x00, 0x90, 0x77, 0x53, 0xDE, 0x00, 0x00, 0x00, 0x0C, 0x49, 0x44, 0x41, 0x54, 0x78,
      0x9C, 0x63, 0xF8, 0xCF, 0xC0, 0x00, 0x00, 0x03, 0x01, 0x01, 0x00, 0xC9, 0xFE, 0x92,
      0xEF, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82,
  };
  return [NSData dataWithBytes:bytes length:sizeof(bytes)];
}

static void test_invalid_inputs_rejected_without_enqueue(void) {
  __block int appliedCount = 0;
  __block int completedCount = 0;
  MBIosPasteboardQueue *q = [[MBIosPasteboardQueue alloc] initWithLabel:"dev.invar.pasteboard.test.invalid"
                                                                  apply:^BOOL(MBIosPasteboardWrite *write) {
                                                                    (void)write;
                                                                    appliedCount++;
                                                                    return YES;
                                                                  }
                                                               complete:^(int32_t reqId, BOOL ok) {
                                                                 (void)reqId;
                                                                 (void)ok;
                                                                 completedCount++;
                                                               }];

  static const uint8_t pngSig[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
  static const uint8_t corruptPng[20] = {
      0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A,
      0x00, 0x00, 0x00, 0x04, 'B',  'O',  'G',  'U',
      0xDE, 0xAD, 0xBE, 0xEF,
  };

  CHECK([q enqueue:nil reqId:1] == 0, "nil write rejected");
  CHECK([q enqueue:mb_ios_pasteboard_write_string(nil) reqId:2] == 0, "nil string rejected");
  CHECK([q enqueue:mb_ios_pasteboard_write_html(nil, nil) reqId:3] == 0, "nil html/text rejected");
  CHECK([q enqueue:mb_ios_pasteboard_write_html(@"", @"") reqId:4] == 0, "empty html/text rejected");
  CHECK([q enqueue:mb_ios_pasteboard_write_image(nil) reqId:5] == 0, "nil imageData rejected");
  CHECK([q enqueue:mb_ios_pasteboard_write_image([NSData data]) reqId:6] == 0, "empty imageData rejected");
  CHECK([q enqueue:mb_ios_pasteboard_write_image([@"not a picture at all" dataUsingEncoding:NSUTF8StringEncoding])
             reqId:7] == 0,
        "non-image bytes rejected");
  CHECK([q enqueue:mb_ios_pasteboard_write_image([NSData dataWithBytes:pngSig length:sizeof(pngSig)]) reqId:8] == 0,
        "truncated PNG signature rejected");
  NSData *truncatedIhdrOnly = [valid_1x1_png() subdataWithRange:NSMakeRange(0, 33)];
  CHECK([q enqueue:mb_ios_pasteboard_write_image(truncatedIhdrOnly) reqId:14] == 0,
        "33-byte truncated PNG (IHDR only, no IDAT) rejected");
  CHECK([q enqueue:mb_ios_pasteboard_write_image([NSData dataWithBytes:corruptPng length:sizeof(corruptPng)])
             reqId:9] == 0,
        "corrupt PNG chunk rejected");
  CHECK([q enqueue:mb_ios_pasteboard_write_png_item(nil) reqId:10] == 0, "nil png rejected");
  CHECK([q enqueue:mb_ios_pasteboard_write_png_item([NSData data]) reqId:11] == 0, "empty png rejected");
  CHECK([q enqueue:mb_ios_pasteboard_write_secret(nil, 1000.0, kPlainUTI, kLocalOnlyOpt, kExpirationOpt)
             reqId:12] == 0,
        "nil secret rejected");
  CHECK([q enqueue:mb_ios_pasteboard_write_secret(@"s", 1000.0, @"", kLocalOnlyOpt, kExpirationOpt) reqId:13] == 0,
        "empty UTI rejected");

  MBIosPasteboardWrite *pending = nil;
  CHECK(![q copyPendingWrite:&pending] && pending == nil, "no pending shadow after rejected writes");
  [q waitUntilDrained];
  CHECK(appliedCount == 0 && completedCount == 0, "nothing applied/completed for rejected writes");
}

static void test_nonblocking_fifo_serial_shadow_and_completion(void) {
  dispatch_semaphore_t enteredFirst = dispatch_semaphore_create(0);
  dispatch_semaphore_t releaseFirst = dispatch_semaphore_create(0);
  dispatch_semaphore_t releaseRest = dispatch_semaphore_create(0);
  __block _Atomic int active = 0;
  __block _Atomic int maxActive = 0;
  __block _Atomic int sawMainThread = 0;
  __block _Atomic int badQos = 0;
  NSMutableArray<MBIosPasteboardWrite *> *applied = [NSMutableArray array];
  NSMutableArray<NSArray<NSNumber *> *> *completed = [NSMutableArray array];
  NSLock *lock = [NSLock new];

  MBIosPasteboardQueue *q = [[MBIosPasteboardQueue alloc] initWithLabel:"dev.invar.pasteboard.test.fifo"
                                                                  apply:^BOOL(MBIosPasteboardWrite *write) {
                                                                    int cur = atomic_fetch_add(&active, 1) + 1;
                                                                    int prevMax = atomic_load(&maxActive);
                                                                    while (cur > prevMax &&
                                                                           !atomic_compare_exchange_weak(&maxActive, &prevMax, cur)) {
                                                                    }
                                                                    if (pthread_main_np() != 0) atomic_store(&sawMainThread, 1);
                                                                    if (qos_class_self() != QOS_CLASS_USER_INITIATED) atomic_store(&badQos, 1);

                                                                    [lock lock];
                                                                    NSUInteger idx = applied.count;
                                                                    [applied addObject:write];
                                                                    [lock unlock];

                                                                    if (idx == 0) {
                                                                      dispatch_semaphore_signal(enteredFirst);
                                                                      dispatch_semaphore_wait(releaseFirst, DISPATCH_TIME_FOREVER);
                                                                    } else if (idx == 1) {
                                                                      dispatch_semaphore_wait(releaseRest, DISPATCH_TIME_FOREVER);
                                                                    }
                                                                    atomic_fetch_sub(&active, 1);
                                                                    // Simulate write 3 failing on the pasteboard daemon.
                                                                    return idx != 2;
                                                                  }
                                                               complete:^(int32_t reqId, BOOL ok) {
                                                                 [lock lock];
                                                                 [completed addObject:@[ @(reqId), @(ok ? 1 : 0) ]];
                                                                 [lock unlock];
                                                               }];

  NSMutableString *s1 = [NSMutableString stringWithString:@"first"];
  NSMutableString *htmlText = [NSMutableString stringWithString:@"plain"];
  NSMutableString *htmlBody = [NSMutableString stringWithString:@"<b>hi</b>"];
  NSMutableData *imgBytes = [valid_1x1_png() mutableCopy];
  NSData *imgSnapshot = [imgBytes copy];
  NSMutableString *secret = [NSMutableString stringWithString:@"s3cr3t"];
  NSMutableData *pngBytes = [NSMutableData dataWithBytes:"PNG1" length:4];

  CFTimeInterval t0 = CFAbsoluteTimeGetCurrent();
  CHECK([q enqueue:mb_ios_pasteboard_write_string(s1) reqId:101] == 1, "write 1 queued");
  CHECK(dispatch_semaphore_wait(enteredFirst, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
        "worker started write 1");

  // Enqueue 5 more writes while write 1 is blocked; caller must return immediately.
  CHECK([q enqueue:mb_ios_pasteboard_write_html(htmlText, htmlBody) reqId:0] == 1, "write 2 (fire-and-forget) queued");
  CHECK([q enqueue:mb_ios_pasteboard_write_image(imgBytes) reqId:103] == 1, "write 3 (failing image) queued");
  CHECK([q enqueue:mb_ios_pasteboard_write_secret(secret, 60000.0, kPlainUTI, kLocalOnlyOpt, kExpirationOpt)
             reqId:104] == 1,
        "write 4 queued");
  CHECK([q enqueue:mb_ios_pasteboard_write_png_item(pngBytes) reqId:0] == 1, "write 5 (fire-and-forget) queued");
  CHECK([q enqueue:mb_ios_pasteboard_write_string(@"") reqId:106] == 1, "write 6 (empty clear) queued");
  CFTimeInterval elapsed = CFAbsoluteTimeGetCurrent() - t0;
  CHECK(elapsed < 0.5, "enqueue never blocked on stalled worker (elapsed=%.4fs)", elapsed);

  // Mutate all caller buffers immediately after enqueueing.
  [s1 setString:@"MUTATED1"];
  [htmlText setString:@"MUTATED2"];
  [htmlBody setString:@"<i>MUTATED</i>"];
  [imgBytes replaceBytesInRange:NSMakeRange(0, 4) withBytes:"XXXX"];
  [secret setString:@"MUTATED3"];
  [pngBytes replaceBytesInRange:NSMakeRange(0, 4) withBytes:"YYYY"];

  // No completion may fire before the blocked write finishes.
  [lock lock];
  CHECK(completed.count == 0, "no completion while write 1 blocked");
  [lock unlock];

  // Pending shadow shows write 6 (empty string clear), not write 1.
  MBIosPasteboardWrite *pending = nil;
  CHECK([q copyPendingWrite:&pending] && pending.kind == MBIosPasteboardWriteString &&
            [pending.text isEqualToString:@""] && !mb_ios_pasteboard_shadow_has_pasteable(pending),
        "latest shadow is write 6 (empty string)");

  // Release write 1; write 2 still blocks the queue, so shadow must remain write 6.
  dispatch_semaphore_signal(releaseFirst);
  usleep(20000);
  CHECK([q copyPendingWrite:&pending] && pending.kind == MBIosPasteboardWriteString &&
            [pending.text isEqualToString:@""],
        "completing earlier write 1 must not clear newer pending shadow");

  dispatch_semaphore_signal(releaseRest);
  [q waitUntilDrained];

  CHECK(![q copyPendingWrite:&pending] && pending == nil, "shadow cleared once drained");
  CHECK(atomic_load(&maxActive) == 1, "serial queue max concurrency must be 1, got %d", atomic_load(&maxActive));
  CHECK(atomic_load(&sawMainThread) == 0, "apply never ran on main thread");
  CHECK(atomic_load(&badQos) == 0, "apply ran with QOS_CLASS_USER_INITIATED");

  CHECK(applied.count == 6, "all 6 writes applied, got %lu", (unsigned long)applied.count);
  if (applied.count == 6) {
    CHECK(applied[0].kind == MBIosPasteboardWriteString && [applied[0].text isEqualToString:@"first"],
          "write 1 preserved immutable text");
    NSDictionary *htmlItem = applied[1].items.firstObject;
    NSData *expectedHtml = [@"<meta charset=\"utf-8\"><b>hi</b>" dataUsingEncoding:NSUTF8StringEncoding];
    CHECK(applied[1].kind == MBIosPasteboardWriteItems && [applied[1].text isEqualToString:@"plain"] &&
              [htmlItem[kPlainUTI] isEqualToString:@"plain"] && [htmlItem[@"public.html"] isEqualToData:expectedHtml],
          "write 2 preserved immutable plain text and UTF-8 public.html bytes");
    CHECK(applied[2].kind == MBIosPasteboardWriteImage && [applied[2].imageData isEqualToData:imgSnapshot],
          "write 3 preserved immutable image bytes");
    NSDictionary *secretItem = applied[3].items.firstObject;
    CHECK(applied[3].kind == MBIosPasteboardWriteSecretItems && [secretItem[kPlainUTI] isEqualToString:@"s3cr3t"] &&
              [applied[3].options[kLocalOnlyOpt] isEqual:@YES] &&
              [applied[3].options[kExpirationOpt] isKindOfClass:NSDate.class] && applied[3].expirationDate != nil,
          "write 4 preserved immutable secret item and options");
    NSDictionary *pngItem = applied[4].items.firstObject;
    CHECK(applied[4].kind == MBIosPasteboardWriteItems &&
              [pngItem[@"public.png"] isEqualToData:[NSData dataWithBytes:"PNG1" length:4]] &&
              [applied[4].imageData isEqualToData:[NSData dataWithBytes:"PNG1" length:4]],
          "write 5 preserved immutable public.png bytes");
    CHECK(applied[5].kind == MBIosPasteboardWriteString && [applied[5].text isEqualToString:@""],
          "write 6 preserved empty clear string");
  }

  NSArray *wantCompleted = @[
    @[ @101, @1 ],
    @[ @103, @0 ],
    @[ @104, @1 ],
    @[ @106, @1 ],
  ];
  CHECK([completed isEqualToArray:wantCompleted], "completion reports exact reqIds/outcomes in FIFO order");
}

static void test_shadow_kinds_clear_ms_and_expired_secret_skip(void) {
  dispatch_semaphore_t hold = dispatch_semaphore_create(0);
  dispatch_semaphore_t entered = dispatch_semaphore_create(0);
  NSMutableArray<NSString *> *appliedTexts = [NSMutableArray array];
  NSMutableArray<NSArray<NSNumber *> *> *completed = [NSMutableArray array];
  NSLock *lock = [NSLock new];
  __block _Atomic int shouldFail = 0;

  MBIosPasteboardQueue *q = [[MBIosPasteboardQueue alloc] initWithLabel:"dev.invar.pasteboard.test.shadow"
                                                                  apply:^BOOL(MBIosPasteboardWrite *write) {
                                                                    [lock lock];
                                                                    [appliedTexts addObject:write.text ?: @"<none>"];
                                                                    [lock unlock];
                                                                    dispatch_semaphore_signal(entered);
                                                                    dispatch_semaphore_wait(hold, DISPATCH_TIME_FOREVER);
                                                                    return atomic_load(&shouldFail) == 0;
                                                                  }
                                                               complete:^(int32_t reqId, BOOL ok) {
                                                                 [lock lock];
                                                                 [completed addObject:@[ @(reqId), @(ok ? 1 : 0) ]];
                                                                 [lock unlock];
                                                               }];

  CHECK([q enqueue:mb_ios_pasteboard_write_string(@"hello") reqId:0] == 1, "seed string queued");
  CHECK(dispatch_semaphore_wait(entered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0, "worker blocked");

  MBIosPasteboardWrite *p = nil;
  CHECK([q copyPendingWrite:&p] && mb_ios_pasteboard_shadow_has_pasteable(p) &&
            [mb_ios_pasteboard_shadow_strings(p) isEqualToString:@"hello"] &&
            mb_ios_pasteboard_shadow_image_data(p) == nil && mb_ios_pasteboard_shadow_html_data(p) == nil,
        "string shadow visible");

  CHECK([q enqueue:mb_ios_pasteboard_write_html(@"", @"<p>only</p>") reqId:0] == 1, "html-only queued");
  CHECK([q copyPendingWrite:&p] && !mb_ios_pasteboard_shadow_has_pasteable(p) &&
            mb_ios_pasteboard_shadow_strings(p) == nil && mb_ios_pasteboard_shadow_image_data(p) == nil,
        "html-only shadow reports no pasteable string/image");
  NSData *only = [@"<meta charset=\"utf-8\"><p>only</p>" dataUsingEncoding:NSUTF8StringEncoding];
  CHECK([mb_ios_pasteboard_shadow_html_data(p) isEqualToData:only], "html-only shadow says its HTML");

  NSData *img = valid_1x1_png();
  CHECK([q enqueue:mb_ios_pasteboard_write_image(img) reqId:0] == 1, "image queued");
  CHECK([q copyPendingWrite:&p] && mb_ios_pasteboard_shadow_has_pasteable(p) &&
            mb_ios_pasteboard_shadow_strings(p) == nil && [mb_ios_pasteboard_shadow_image_data(p) isEqualToData:img],
        "image shadow visible without string");

  double noExpValues[] = {0.0, -100.0, NAN, INFINITY, -INFINITY};
  for (size_t i = 0; i < sizeof(noExpValues) / sizeof(noExpValues[0]); i++) {
    NSString *lbl = [NSString stringWithFormat:@"no-exp-%zu", i];
    CHECK([q enqueue:mb_ios_pasteboard_write_secret(lbl, noExpValues[i], kPlainUTI, kLocalOnlyOpt, kExpirationOpt)
               reqId:0] == 1,
          "non-expiring secret %zu queued", i);
    CHECK([q copyPendingWrite:&p] && p.expirationDate == nil && p.options[kExpirationOpt] == nil &&
              [mb_ios_pasteboard_shadow_strings(p) isEqualToString:lbl],
          "clear_ms=%f omits expiration and stays visible", noExpValues[i]);
  }

  // Enqueue a short-lived secret behind the blocked queue and let it expire before the worker reaches it.
  CHECK([q enqueue:mb_ios_pasteboard_write_secret(@"short-lived", 40.0, kPlainUTI, kLocalOnlyOpt, kExpirationOpt)
             reqId:201] == 1,
        "expiring secret queued");
  CHECK([q copyPendingWrite:&p] && [mb_ios_pasteboard_shadow_strings(p) isEqualToString:@"short-lived"],
        "expiring secret initially visible");
  usleep(80000);
  CHECK([q copyPendingWrite:&p] && mb_ios_pasteboard_shadow_strings(p) == nil &&
            !mb_ios_pasteboard_shadow_has_pasteable(p),
        "expired secret shadow is hidden before write finishes");

  // Unblock the 8 non-expiring writes; the 9th (expired secret) must be skipped without calling apply.
  for (int i = 0; i < 8; i++) dispatch_semaphore_signal(hold);
  [q waitUntilDrained];
  CHECK(![q copyPendingWrite:&p], "drained after expired secret");
  CHECK(appliedTexts.count == 8 && ![appliedTexts containsObject:@"short-lived"],
        "expired secret must not be submitted to apply (count=%lu)", (unsigned long)appliedTexts.count);
  CHECK(([completed isEqualToArray:@[ @[ @201, @0 ] ]]), "expired secret completes with ok=NO");

  // Failing apply still clears the pending shadow and reports ok=NO.
  atomic_store(&shouldFail, 1);
  CHECK([q enqueue:mb_ios_pasteboard_write_string(@"will-fail") reqId:202] == 1, "failing write queued");
  dispatch_semaphore_signal(hold);
  [q waitUntilDrained];
  CHECK(![q copyPendingWrite:&p], "shadow cleared even when apply returns NO");
  CHECK(([completed.lastObject isEqualToArray:@[ @202, @0 ]]), "failing apply completes with ok=NO");
}

static void test_concurrent_enqueue_preserves_shadow_and_fifo_order(void) {
  dispatch_semaphore_t entered = dispatch_semaphore_create(0);
  dispatch_semaphore_t release = dispatch_semaphore_create(0);
  NSMutableArray<NSString *> *applied = [NSMutableArray array];
  NSMutableArray<NSNumber *> *completedIds = [NSMutableArray array];
  NSLock *lock = [NSLock new];
  __block _Atomic int maxActive = 0;
  __block _Atomic int active = 0;

  MBIosPasteboardQueue *q = [[MBIosPasteboardQueue alloc] initWithLabel:"dev.invar.pasteboard.test.concurrent"
                                                                  apply:^BOOL(MBIosPasteboardWrite *write) {
                                                                    int cur = atomic_fetch_add(&active, 1) + 1;
                                                                    int prev = atomic_load(&maxActive);
                                                                    while (cur > prev &&
                                                                           !atomic_compare_exchange_weak(&maxActive, &prev, cur)) {
                                                                    }
                                                                    [lock lock];
                                                                    BOOL first = (applied.count == 0);
                                                                    [applied addObject:write.text ?: @""];
                                                                    [lock unlock];
                                                                    if (first) {
                                                                      dispatch_semaphore_signal(entered);
                                                                      dispatch_semaphore_wait(release, DISPATCH_TIME_FOREVER);
                                                                    }
                                                                    atomic_fetch_sub(&active, 1);
                                                                    return YES;
                                                                  }
                                                               complete:^(int32_t reqId, BOOL ok) {
                                                                 (void)ok;
                                                                 [lock lock];
                                                                 [completedIds addObject:@(reqId)];
                                                                 [lock unlock];
                                                               }];

  CHECK([q enqueue:mb_ios_pasteboard_write_string(@"barrier") reqId:1] == 1, "barrier queued");
  CHECK(dispatch_semaphore_wait(entered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0, "barrier entered");

  const int threads = 4;
  const int perThread = 25;
  dispatch_group_t grp = dispatch_group_create();
  for (int t = 0; t < threads; t++) {
    dispatch_group_async(grp, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
      for (int i = 0; i < perThread; i++) {
        int32_t rid = 10 + t * perThread + i;
        NSString *val = [NSString stringWithFormat:@"t%d-i%d", t, i];
        CHECK([q enqueue:mb_ios_pasteboard_write_string(val) reqId:rid] == 1, "concurrent enqueue ok");
      }
    });
  }
  dispatch_group_wait(grp, DISPATCH_TIME_FOREVER);

  // Before releasing the barrier, the shadow MUST equal the final item that will be applied.
  MBIosPasteboardWrite *lastPending = nil;
  CHECK([q copyPendingWrite:&lastPending] && lastPending.text != nil, "shadow populated under concurrent enqueue");
  NSString *shadowLastText = [lastPending.text copy];

  dispatch_semaphore_signal(release);
  [q waitUntilDrained];

  MBIosPasteboardWrite *after = nil;
  CHECK(![q copyPendingWrite:&after], "shadow cleared after concurrent drain");
  CHECK(atomic_load(&maxActive) == 1, "concurrent queue remained strictly serial");
  CHECK(applied.count == (NSUInteger)(1 + threads * perThread), "all concurrent writes applied, got %lu",
        (unsigned long)applied.count);
  CHECK(completedIds.count == (NSUInteger)(1 + threads * perThread), "all concurrent completions fired");
  CHECK([applied.lastObject isEqualToString:shadowLastText],
        "final applied item (%s) must match final pending shadow (%s)",
        applied.lastObject.UTF8String, shadowLastText.UTF8String);
}

static void test_probe_coalescing_staleness_and_write_snapshot_sync(void) {
  dispatch_semaphore_t enteredProbe = dispatch_semaphore_create(0);
  dispatch_semaphore_t releaseProbe = dispatch_semaphore_create(0);
  dispatch_semaphore_t enteredWrite = dispatch_semaphore_create(0);
  dispatch_semaphore_t releaseWrite = dispatch_semaphore_create(0);
  __block _Atomic int probeCalls = 0;
  __block _Atomic int probeSawMain = 0;
  __block _Atomic int probeShouldFail = 0;
  __block _Atomic int probeBlockFirst = 1;
  __block _Atomic int probeStr = 1;
  __block _Atomic int probeImg = 0;
  __block _Atomic int probeHtml = 0;
  __block _Atomic int writeShouldFail = 0;
  __block _Atomic int writeBlock = 0;
  __block _Atomic int writeNum = 0;
  dispatch_semaphore_t enteredWrite2 = dispatch_semaphore_create(0);

  MBIosPasteboardQueue *q =
      [[MBIosPasteboardQueue alloc] initWithLabel:"dev.invar.pasteboard.test.probe"
          apply:^BOOL(MBIosPasteboardWrite *write) {
            (void)write;
            if (atomic_load(&writeBlock)) {
              int wn = atomic_fetch_add(&writeNum, 1) + 1;
              if (wn == 1) dispatch_semaphore_signal(enteredWrite);
              if (wn == 2) dispatch_semaphore_signal(enteredWrite2);
              dispatch_semaphore_wait(releaseWrite, DISPATCH_TIME_FOREVER);
            }
            return atomic_load(&writeShouldFail) == 0;
          }
          probe:^BOOL(MBIosPasteboardProbe *outProbe) {
            int n = atomic_fetch_add(&probeCalls, 1) + 1;
            if (pthread_main_np() != 0) atomic_store(&probeSawMain, 1);
            // Sample before blocking so probe 1 captures the pre-mutation values (str=1) and
            // coalesced follow-up probe 2 captures the post-mutation values (img=1, html=1).
            BOOL s = atomic_load(&probeStr) != 0;
            BOOL im = atomic_load(&probeImg) != 0;
            BOOL h = atomic_load(&probeHtml) != 0;
            if (n == 1 && atomic_load(&probeBlockFirst)) {
              dispatch_semaphore_signal(enteredProbe);
              dispatch_semaphore_wait(releaseProbe, DISPATCH_TIME_FOREVER);
            }
            if (atomic_load(&probeShouldFail)) return NO;
            outProbe->hasStrings = s;
            outProbe->hasImages = im;
            outProbe->hasHtml = h;
            return YES;
          }
          complete:nil];

  // Cold state before first probe completes.
  MBIosPasteboardProbe cold = [q probeSnapshot];
  CHECK(!cold.probed && !cold.stale && !cold.hasStrings && !cold.hasImages && !cold.hasHtml && cold.probeSeq == 0,
        "initial snapshot is unprobed");

  // Trigger probe 1 (sampled str=1, then blocks on semaphore), then burst 20 more scheduleProbe calls.
  CFTimeInterval t0 = CFAbsoluteTimeGetCurrent();
  [q scheduleProbe];
  CHECK(dispatch_semaphore_wait(enteredProbe, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
        "probe 1 started off-main");
  for (int i = 0; i < 20; i++) [q scheduleProbe];
  CFTimeInterval elapsed = CFAbsoluteTimeGetCurrent() - t0;
  CHECK(elapsed < 0.5, "scheduleProbe burst stayed non-blocking (elapsed=%.4fs)", elapsed);
  CHECK(![q probeSnapshot].probed, "snapshot stays unprobed while probe 1 is blocked");

  // Mutate simulated pasteboard before releasing probe 1: probe 1 already sampled old values (str=1),
  // coalesced follow-up probe 2 must observe the new values (img=1, html=1).
  atomic_store(&probeStr, 0);
  atomic_store(&probeImg, 1);
  atomic_store(&probeHtml, 1);
  dispatch_semaphore_signal(releaseProbe);
  [q waitUntilDrained];

  CHECK(atomic_load(&probeSawMain) == 0, "probe never ran on main thread");
  CHECK(atomic_load(&probeCalls) == 2, "burst coalesced to exactly 2 probes, got %d", atomic_load(&probeCalls));
  MBIosPasteboardProbe afterBurst = [q probeSnapshot];
  CHECK(afterBurst.probed && !afterBurst.stale && !afterBurst.hasStrings && afterBurst.hasImages &&
            afterBurst.hasHtml && afterBurst.probeSeq > 0,
        "coalesced follow-up probe captured latest state");

  // Failed probe preserves previous valid snapshot.
  atomic_store(&probeShouldFail, 1);
  [q scheduleProbe];
  [q waitUntilDrained];
  MBIosPasteboardProbe afterFail = [q probeSnapshot];
  CHECK(afterFail.probed && !afterFail.stale && !afterFail.hasStrings && afterFail.hasImages && afterFail.hasHtml &&
            afterFail.probeSeq == afterBurst.probeSeq,
        "failed probe must not clobber previous snapshot");
  atomic_store(&probeShouldFail, 0);

  // Pending write takes priority over cached snapshot; snapshot updates atomically on apply.
  atomic_store(&writeBlock, 1);
  CHECK([q enqueue:mb_ios_pasteboard_write_string(@"pending-str") reqId:0] == 1, "write 1 queued");
  CHECK(dispatch_semaphore_wait(enteredWrite, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
        "write 1 blocked");
  MBIosPasteboardWrite *pending = nil;
  CHECK([q copyPendingWrite:&pending] && [mb_ios_pasteboard_shadow_strings(pending) isEqualToString:@"pending-str"],
        "pending shadow overrides stale cache");
  // Queue a second write (html-only) while write 1 is blocked.
  CHECK([q enqueue:mb_ios_pasteboard_write_html(@"", @"<p>only</p>") reqId:0] == 1, "write 2 queued");
  dispatch_semaphore_signal(releaseWrite);
  CHECK(dispatch_semaphore_wait(enteredWrite2, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
        "write 2 entered apply");
  // Write 1 finished, write 2 is still blocked: shadow must still be write 2 and cache must not show write 1.
  CHECK([q copyPendingWrite:&pending] && mb_ios_pasteboard_shadow_html_data(pending) != nil,
        "write 2 stays in pending shadow while blocked");
  MBIosPasteboardProbe midSnap = [q probeSnapshot];
  CHECK(midSnap.probeSeq == afterBurst.probeSeq, "earlier write must not overwrite snapshot before latest write");
  atomic_store(&writeBlock, 0);
  dispatch_semaphore_signal(releaseWrite);
  [q waitUntilDrained];
  CHECK(![q copyPendingWrite:&pending], "drained after write 2");
  MBIosPasteboardProbe afterHtml = [q probeSnapshot];
  CHECK(afterHtml.probed && !afterHtml.stale && !afterHtml.hasStrings && !afterHtml.hasImages && afterHtml.hasHtml &&
            afterHtml.probeSeq > afterBurst.probeSeq,
        "snapshot updated atomically to html-only write 2");

  // Empty string clear updates snapshot to empty.
  CHECK([q enqueue:mb_ios_pasteboard_write_string(@"") reqId:0] == 1, "clear queued");
  [q waitUntilDrained];
  MBIosPasteboardProbe afterClear = [q probeSnapshot];
  CHECK(afterClear.probed && !afterClear.stale && !afterClear.hasStrings && !afterClear.hasImages &&
            !afterClear.hasHtml && afterClear.probeSeq > afterHtml.probeSeq,
        "empty clear updates snapshot to empty");

  // Expiring secret applied succeeds; simulate system clearing the item when expirationDate fires.
  atomic_store(&probeStr, 1);
  atomic_store(&probeImg, 0);
  atomic_store(&probeHtml, 0);
  CHECK([q enqueue:mb_ios_pasteboard_write_secret(@"temp-secret", 60.0, kPlainUTI, kLocalOnlyOpt, kExpirationOpt)
             reqId:0] == 1,
        "secret queued");
  [q waitUntilDrained];
  MBIosPasteboardProbe secretLive = [q probeSnapshot];
  CHECK(secretLive.probed && !secretLive.stale && secretLive.hasStrings && !secretLive.hasImages &&
            !secretLive.hasHtml,
        "freshly applied secret visible in snapshot");
  int callsBeforeSecretExpiry = atomic_load(&probeCalls);
  atomic_store(&probeStr, 0);
  atomic_store(&probeImg, 0);
  atomic_store(&probeHtml, 0);
  // Wait for the expiry-scheduled background re-probe to run (bounded poll via short usleep).
  for (int i = 0; i < 200 && atomic_load(&probeCalls) == callsBeforeSecretExpiry; i++) {
    usleep(10000);
  }
  [q waitUntilDrained];
  CHECK(atomic_load(&probeCalls) == callsBeforeSecretExpiry + 1, "expiry timer triggered one re-probe");
  MBIosPasteboardProbe secretGone = [q probeSnapshot];
  CHECK(secretGone.probed && !secretGone.stale && !secretGone.hasStrings && !secretGone.hasImages &&
            !secretGone.hasHtml,
        "expiry re-probe cleared snapshot once system pasteboard expired");

  // Failing write schedules a background re-probe so snapshot reconciles with pasteboard.
  atomic_store(&probeStr, 0);
  atomic_store(&probeImg, 1);
  atomic_store(&probeHtml, 0);
  int callsBeforeFailWrite = atomic_load(&probeCalls);
  atomic_store(&writeShouldFail, 1);
  CHECK([q enqueue:mb_ios_pasteboard_write_string(@"nope") reqId:0] == 1, "failing write queued");
  [q waitUntilDrained];
  // Wait for the follow-up probe enqueued inside the failing write completion.
  [q waitUntilDrained];
  atomic_store(&writeShouldFail, 0);
  CHECK(atomic_load(&probeCalls) == callsBeforeFailWrite + 1, "failing write triggered one re-probe");
  MBIosPasteboardProbe afterFailWrite = [q probeSnapshot];
  CHECK(afterFailWrite.probed && !afterFailWrite.stale && !afterFailWrite.hasStrings && afterFailWrite.hasImages &&
            !afterFailWrite.hasHtml,
        "re-probe reconciled snapshot after failing write");

  // Stale probe started before a local write must be rejected BEFORE the write finishes.
  dispatch_semaphore_t enteredStale = dispatch_semaphore_create(0);
  dispatch_semaphore_t releaseStale = dispatch_semaphore_create(0);
  dispatch_semaphore_t enteredClear = dispatch_semaphore_create(0);
  dispatch_semaphore_t releaseClear = dispatch_semaphore_create(0);
  __block _Atomic int staleCalls = 0;
  __block _Atomic int clearCalls = 0;
  MBIosPasteboardQueue *sq =
      [[MBIosPasteboardQueue alloc] initWithLabel:"dev.invar.pasteboard.test.stale"
          apply:^BOOL(MBIosPasteboardWrite *write) {
            (void)write;
            if (atomic_fetch_add(&clearCalls, 1) == 1) {
              dispatch_semaphore_signal(enteredClear);
              dispatch_semaphore_wait(releaseClear, DISPATCH_TIME_FOREVER);
            }
            return YES;
          }
          probe:^BOOL(MBIosPasteboardProbe *outProbe) {
            outProbe->hasStrings = YES;
            outProbe->hasImages = NO;
            outProbe->hasHtml = NO;
            if (atomic_fetch_add(&staleCalls, 1) == 0) {
              dispatch_semaphore_signal(enteredStale);
              dispatch_semaphore_wait(releaseStale, DISPATCH_TIME_FOREVER);
            }
            return YES;
          }
          complete:nil];
  // Seed snapshot to empty (probed=YES, hasStrings=NO).
  CHECK([sq enqueue:mb_ios_pasteboard_write_string(@"") reqId:0] == 1, "seed clear queued");
  [sq waitUntilDrained];
  MBIosPasteboardProbe seedSnap = [sq probeSnapshot];
  CHECK(seedSnap.probed && !seedSnap.stale && !seedSnap.hasStrings, "seed snapshot empty");
  [sq scheduleProbe];
  CHECK(dispatch_semaphore_wait(enteredStale, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
        "stale probe entered");
  // Enqueue a clear write while the stale probe is in flight.
  CHECK([sq enqueue:mb_ios_pasteboard_write_string(@"") reqId:0] == 1, "clear queued during stale probe");
  dispatch_semaphore_signal(releaseStale);
  // Waiting for enteredClear proves the stale probe has already returned while the clear write has NOT finished.
  CHECK(dispatch_semaphore_wait(enteredClear, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
        "clear write entered after stale probe returned");
  MBIosPasteboardProbe rejectedCheck = [sq probeSnapshot];
  CHECK(rejectedCheck.probed && !rejectedCheck.stale && !rejectedCheck.hasStrings &&
            rejectedCheck.probeSeq == seedSnap.probeSeq,
        "stale probe rejected before clear write completed");
  dispatch_semaphore_signal(releaseClear);
  [sq waitUntilDrained];
  MBIosPasteboardProbe staleCheck = [sq probeSnapshot];
  CHECK(staleCheck.probed && !staleCheck.stale && !staleCheck.hasStrings && !staleCheck.hasImages &&
            !staleCheck.hasHtml,
        "final snapshot remains empty after clear write");
}

static void test_probe_invalidation_fail_open_and_failed_write_stale(void) {
  dispatch_semaphore_t enteredP2 = dispatch_semaphore_create(0);
  dispatch_semaphore_t releaseP2 = dispatch_semaphore_create(0);
  dispatch_semaphore_t enteredP3 = dispatch_semaphore_create(0);
  dispatch_semaphore_t releaseP3 = dispatch_semaphore_create(0);
  dispatch_semaphore_t enteredReprobe = dispatch_semaphore_create(0);
  dispatch_semaphore_t releaseReprobe = dispatch_semaphore_create(0);
  dispatch_semaphore_t enteredBarrier = dispatch_semaphore_create(0);
  dispatch_semaphore_t releaseBarrier = dispatch_semaphore_create(0);

  __block _Atomic int probeCall = 0;
  __block _Atomic int probeStr = 0;
  __block _Atomic int probeImg = 0;
  __block _Atomic int writeMode = 0;  // 0=ok, 1=fail, 2=barrier

  MBIosPasteboardQueue *q =
      [[MBIosPasteboardQueue alloc] initWithLabel:"dev.invar.pasteboard.test.invalidate"
          apply:^BOOL(MBIosPasteboardWrite *write) {
            (void)write;
            int mode = atomic_load(&writeMode);
            if (mode == 2) {
              dispatch_semaphore_signal(enteredBarrier);
              dispatch_semaphore_wait(releaseBarrier, DISPATCH_TIME_FOREVER);
              return YES;
            }
            return mode == 0;
          }
          probe:^BOOL(MBIosPasteboardProbe *outProbe) {
            int n = atomic_fetch_add(&probeCall, 1) + 1;
            BOOL s = atomic_load(&probeStr) != 0;
            BOOL im = atomic_load(&probeImg) != 0;
            if (n == 2) {
              dispatch_semaphore_signal(enteredP2);
              dispatch_semaphore_wait(releaseP2, DISPATCH_TIME_FOREVER);
            } else if (n == 3) {
              dispatch_semaphore_signal(enteredP3);
              dispatch_semaphore_wait(releaseP3, DISPATCH_TIME_FOREVER);
            } else if (n == 5) {
              dispatch_semaphore_signal(enteredReprobe);
              dispatch_semaphore_wait(releaseReprobe, DISPATCH_TIME_FOREVER);
            }
            outProbe->hasStrings = s;
            outProbe->hasImages = im;
            outProbe->hasHtml = NO;
            return YES;
          }
          complete:nil];

  // Probe 1 establishes confirmed empty snapshot (NO).
  [q scheduleProbe];
  [q waitUntilDrained];
  MBIosPasteboardProbe p1 = [q probeSnapshot];
  CHECK(p1.probed && !p1.stale && !p1.hasStrings, "initial empty snapshot confirmed");

  // External change / activation invalidates old NO immediately so canPerformAction: fails open.
  [q invalidateAndScheduleProbe];
  MBIosPasteboardProbe afterInv = [q probeSnapshot];
  CHECK(afterInv.probed && afterInv.stale && !afterInv.hasStrings, "invalidation marks old NO stale immediately");

  // Probe 2 started with old NO; another notification arrives while probe 2 is blocked in XPC.
  CHECK(dispatch_semaphore_wait(enteredP2, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
        "probe 2 entered");
  atomic_store(&probeStr, 1);
  [q invalidateAndScheduleProbe];
  dispatch_semaphore_signal(releaseP2);
  // Waiting for probe 3 to enter proves probe 2 returned without publishing before probe 3 finishes.
  CHECK(dispatch_semaphore_wait(enteredP3, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
        "follow-up probe 3 entered after probe 2 returned");
  MBIosPasteboardProbe midInv = [q probeSnapshot];
  CHECK(midInv.probed && midInv.stale && !midInv.hasStrings && midInv.probeSeq == p1.probeSeq,
        "superseded probe 2 must not clear stale or clobber snapshot");
  dispatch_semaphore_signal(releaseP3);
  [q waitUntilDrained];
  MBIosPasteboardProbe p3 = [q probeSnapshot];
  CHECK(p3.probed && !p3.stale && p3.hasStrings && p3.probeSeq > p1.probeSeq,
        "probe 3 published fresh YES and cleared stale");

  // Queued invalidation before probe starts must be satisfied by that probe (no dropped probe leaving stale=YES).
  atomic_store(&writeMode, 2);
  CHECK([q enqueue:mb_ios_pasteboard_write_string(@"") reqId:0] == 1, "barrier write queued");
  CHECK(dispatch_semaphore_wait(enteredBarrier, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
        "barrier write entered");
  [q scheduleProbe];
  atomic_store(&probeStr, 1);
  [q invalidateAndScheduleProbe];
  CHECK([q probeSnapshot].stale, "invalidation behind barrier marks snapshot stale");
  atomic_store(&writeMode, 0);
  dispatch_semaphore_signal(releaseBarrier);
  [q waitUntilDrained];
  [q waitUntilDrained];
  MBIosPasteboardProbe p4 = [q probeSnapshot];
  CHECK(p4.probed && !p4.stale && p4.hasStrings, "queued probe satisfied invalidation and cleared stale");

  // Failed write invalidates cached snapshot immediately until the re-probe completes.
  CHECK([q enqueue:mb_ios_pasteboard_write_string(@"") reqId:0] == 1, "clear write queued");
  [q waitUntilDrained];
  MBIosPasteboardProbe beforeFail = [q probeSnapshot];
  CHECK(beforeFail.probed && !beforeFail.stale && !beforeFail.hasStrings, "empty snapshot before failing write");
  atomic_store(&probeStr, 0);
  atomic_store(&probeImg, 1);
  atomic_store(&writeMode, 1);
  CHECK([q enqueue:mb_ios_pasteboard_write_string(@"fail") reqId:0] == 1, "failing write queued");
  CHECK(dispatch_semaphore_wait(enteredReprobe, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
        "re-probe entered after failing write");
  MBIosPasteboardProbe duringReprobe = [q probeSnapshot];
  CHECK(duringReprobe.probed && duringReprobe.stale && !duringReprobe.hasStrings,
        "failing write marks snapshot stale while re-probe is pending");
  dispatch_semaphore_signal(releaseReprobe);
  [q waitUntilDrained];
  MBIosPasteboardProbe afterReprobe = [q probeSnapshot];
  CHECK(afterReprobe.probed && !afterReprobe.stale && !afterReprobe.hasStrings && afterReprobe.hasImages,
        "re-probe after failing write cleared stale and published images");
}

static void test_write_does_not_clobber_invalidation_during_apply(void) {
  dispatch_semaphore_t enteredClear = dispatch_semaphore_create(0);
  dispatch_semaphore_t releaseClear = dispatch_semaphore_create(0);
  dispatch_semaphore_t clearDone = dispatch_semaphore_create(0);
  dispatch_semaphore_t enteredReprobe = dispatch_semaphore_create(0);
  dispatch_semaphore_t releaseReprobe = dispatch_semaphore_create(0);
  dispatch_semaphore_t reprobeDone = dispatch_semaphore_create(0);
  __block _Atomic int probeNum = 0;
  __block _Atomic int probeStr = 0;
  __block _Atomic int probeFail = 0;

  MBIosPasteboardQueue *q =
      [[MBIosPasteboardQueue alloc] initWithLabel:"dev.invar.pasteboard.test.wgen"
          apply:^BOOL(MBIosPasteboardWrite *write) {
            (void)write;
            dispatch_semaphore_signal(enteredClear);
            dispatch_semaphore_wait(releaseClear, DISPATCH_TIME_FOREVER);
            return YES;
          }
          probe:^BOOL(MBIosPasteboardProbe *outProbe) {
            int n = atomic_fetch_add(&probeNum, 1) + 1;
            BOOL s = atomic_load(&probeStr) != 0;
            BOOL shouldFail = atomic_load(&probeFail) != 0;
            if (n == 1) {
              dispatch_semaphore_signal(enteredReprobe);
              dispatch_semaphore_wait(releaseReprobe, DISPATCH_TIME_FOREVER);
              dispatch_semaphore_signal(reprobeDone);
            }
            if (shouldFail) return NO;
            outProbe->hasStrings = s;
            outProbe->hasImages = NO;
            outProbe->hasHtml = NO;
            return YES;
          }
          complete:^(int32_t reqId, BOOL ok) {
            (void)reqId;
            (void)ok;
            dispatch_semaphore_signal(clearDone);
          }];

  // Enqueue a clear write and block inside apply.
  CHECK([q enqueue:mb_ios_pasteboard_write_string(@"") reqId:1] == 1, "clear write queued");
  CHECK(dispatch_semaphore_wait(enteredClear, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
        "clear write entered apply");

  // External copy notification arrives while clear write is in apply.
  atomic_store(&probeStr, 1);
  atomic_store(&probeFail, 1);
  [q invalidateAndScheduleProbe];

  // Release clear write; completion fires before the blocked re-probe finishes.
  dispatch_semaphore_signal(releaseClear);
  CHECK(dispatch_semaphore_wait(clearDone, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
        "clear write completed");
  CHECK([q probeSnapshot].stale, "clear write must NOT stamp stale=NO over invalidation during apply");

  // Let the blocked re-probe run and fail; snapshot must stay stale=YES.
  CHECK(dispatch_semaphore_wait(enteredReprobe, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
        "re-probe entered after clear write");
  dispatch_semaphore_signal(releaseReprobe);
  CHECK(dispatch_semaphore_wait(reprobeDone, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
        "failing re-probe finished");
  [q waitUntilDrained];
  CHECK([q probeSnapshot].stale, "failed re-probe must leave snapshot stale=YES");

  // Valid follow-up probe completes -> stale clears and external copy becomes visible.
  atomic_store(&probeFail, 0);
  [q scheduleProbe];
  [q waitUntilDrained];
  MBIosPasteboardProbe finalSnap = [q probeSnapshot];
  CHECK(finalSnap.probed && !finalSnap.stale && finalSnap.hasStrings,
        "valid re-probe cleared stale and published external text");
}

static void test_expiring_secret_timer_survives_failed_trailing_write(void) {
  dispatch_semaphore_t enteredA = dispatch_semaphore_create(0);
  dispatch_semaphore_t releaseA = dispatch_semaphore_create(0);
  dispatch_semaphore_t bDone = dispatch_semaphore_create(0);
  dispatch_semaphore_t p1Entered = dispatch_semaphore_create(0);
  dispatch_semaphore_t p2Done = dispatch_semaphore_create(0);
  __block _Atomic int writeNum = 0;
  __block _Atomic int probeNum = 0;
  __block _Atomic int mockHasStrings = 1;

  MBIosPasteboardQueue *q =
      [[MBIosPasteboardQueue alloc] initWithLabel:"dev.invar.pasteboard.test.expfail"
          apply:^BOOL(MBIosPasteboardWrite *write) {
            (void)write;
            int wn = atomic_fetch_add(&writeNum, 1) + 1;
            if (wn == 1) {
              dispatch_semaphore_signal(enteredA);
              dispatch_semaphore_wait(releaseA, DISPATCH_TIME_FOREVER);
              return YES;
            }
            // Trailing write B fails.
            return NO;
          }
          probe:^BOOL(MBIosPasteboardProbe *outProbe) {
            int pn = atomic_fetch_add(&probeNum, 1) + 1;
            outProbe->hasStrings = atomic_load(&mockHasStrings) != 0;
            outProbe->hasImages = NO;
            outProbe->hasHtml = NO;
            if (pn == 1) {
              dispatch_semaphore_signal(p1Entered);
            } else if (pn == 2) {
              dispatch_semaphore_signal(p2Done);
            }
            return YES;
          }
          complete:^(int32_t reqId, BOOL ok) {
            if (reqId == 11) {
              CHECK(!ok, "trailing write B completed with ok=NO");
              dispatch_semaphore_signal(bDone);
            }
          }];

  // Enqueue expiring secret A (250ms) and block it in apply.
  CHECK([q enqueue:mb_ios_pasteboard_write_secret(@"otp-a", 250.0, kPlainUTI, kLocalOnlyOpt, kExpirationOpt)
             reqId:10] == 1,
        "secret A queued");
  CHECK(dispatch_semaphore_wait(enteredA, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
        "secret A entered apply");

  // Queue failing trailing write B while A is still in apply.
  CHECK([q enqueue:mb_ios_pasteboard_write_string(@"write-b-fail") reqId:11] == 1, "trailing write B queued");
  dispatch_semaphore_signal(releaseA);

  // Wait for B to fail and its re-probe P1 to run while A is still unexpired.
  CHECK(dispatch_semaphore_wait(bDone, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
        "trailing write B completed");
  CHECK(dispatch_semaphore_wait(p1Entered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
        "re-probe P1 started after failing write B");
  [q waitUntilDrained];
  MBIosPasteboardProbe beforeExp = [q probeSnapshot];
  CHECK(beforeExp.probed && !beforeExp.stale && beforeExp.hasStrings,
        "secret A still visible before expiry after trailing B failed");

  // Simulate iOS expiring secret A, then wait for A's expiry timer re-probe P2.
  atomic_store(&mockHasStrings, 0);
  CHECK(dispatch_semaphore_wait(p2Done, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
        "secret A expiry timer triggered re-probe P2 despite failed trailing write B");
  [q waitUntilDrained];
  MBIosPasteboardProbe afterExp = [q probeSnapshot];
  CHECK(afterExp.probed && !afterExp.stale && !afterExp.hasStrings && !afterExp.hasImages && !afterExp.hasHtml,
        "snapshot cleared after secret A expiry re-probe");
}

static void test_expiring_secret_timer_preserves_external_ordinary_text(void) {
  dispatch_semaphore_t timerProbeDone = dispatch_semaphore_create(0);
  __block _Atomic int mockHasStrings = 1;
  __block _Atomic int probeCalls = 0;

  MBIosPasteboardQueue *q =
      [[MBIosPasteboardQueue alloc] initWithLabel:"dev.invar.pasteboard.test.expord"
          apply:^BOOL(MBIosPasteboardWrite *write) {
            (void)write;
            return YES;
          }
          probe:^BOOL(MBIosPasteboardProbe *outProbe) {
            atomic_fetch_add(&probeCalls, 1);
            outProbe->hasStrings = atomic_load(&mockHasStrings) != 0;
            outProbe->hasImages = NO;
            outProbe->hasHtml = NO;
            dispatch_semaphore_signal(timerProbeDone);
            return YES;
          }
          complete:nil];

  // Write expiring secret A (120ms); keep mockHasStrings=1 simulating external ordinary text copied before expiry.
  CHECK([q enqueue:mb_ios_pasteboard_write_secret(@"otp-123", 120.0, kPlainUTI, kLocalOnlyOpt, kExpirationOpt)
             reqId:0] == 1,
        "expiring secret queued");
  [q waitUntilDrained];
  MBIosPasteboardProbe live = [q probeSnapshot];
  CHECK(live.probed && !live.stale && live.hasStrings, "secret snapshot initially visible");

  CHECK(dispatch_semaphore_wait(timerProbeDone, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
        "expiry timer fired re-probe");
  [q waitUntilDrained];
  MBIosPasteboardProbe ordinary = [q probeSnapshot];
  CHECK(ordinary.probed && !ordinary.stale && ordinary.hasStrings,
        "expiry timer re-probe must NOT falsely mask external ordinary text");

  // Confirm a newer successful write supersedes an older expiring secret's timer (no-op).
  int callsBeforeSuperseded = atomic_load(&probeCalls);
  CHECK([q enqueue:mb_ios_pasteboard_write_secret(@"otp-old", 120.0, kPlainUTI, kLocalOnlyOpt, kExpirationOpt)
             reqId:0] == 1,
        "old secret queued");
  CHECK([q enqueue:mb_ios_pasteboard_write_string(@"ordinary-new") reqId:0] == 1, "newer write queued");
  [q waitUntilDrained];
  usleep(220000);
  CHECK(atomic_load(&probeCalls) == callsBeforeSuperseded,
        "superseded expiring secret timer must be a no-op");
}

static void test_concurrent_probe_and_write_stress(void) {
  __block _Atomic int counter = 0;
  MBIosPasteboardQueue *q =
      [[MBIosPasteboardQueue alloc] initWithLabel:"dev.invar.pasteboard.test.stress"
          apply:^BOOL(MBIosPasteboardWrite *write) {
            (void)write;
            return YES;
          }
          probe:^BOOL(MBIosPasteboardProbe *outProbe) {
            int v = atomic_fetch_add(&counter, 1);
            outProbe->hasStrings = (v & 1) != 0;
            outProbe->hasImages = (v & 2) != 0;
            outProbe->hasHtml = (v & 4) != 0;
            return YES;
          }
          complete:nil];

  dispatch_group_t grp = dispatch_group_create();
  for (int t = 0; t < 4; t++) {
    dispatch_group_async(grp, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
      for (int i = 0; i < 100; i++) {
        int m = (i + t) % 4;
        if (m == 0) {
          [q scheduleProbe];
        } else if (m == 1) {
          [q invalidateAndScheduleProbe];
        } else {
          NSString *s = (i % 2 == 0) ? @"x" : @"";
          [q enqueue:mb_ios_pasteboard_write_string(s) reqId:0];
        }
        MBIosPasteboardWrite *p = nil;
        (void)[q copyPendingWrite:&p];
        (void)[q probeSnapshot];
      }
    });
  }
  dispatch_group_wait(grp, DISPATCH_TIME_FOREVER);
  [q waitUntilDrained];
  MBIosPasteboardWrite *after = nil;
  CHECK(![q copyPendingWrite:&after], "stress drained with no pending shadow");
  MBIosPasteboardProbe finalSnap = [q probeSnapshot];
  CHECK(finalSnap.probed && !finalSnap.stale && finalSnap.probeSeq > 0,
        "stress finished with valid non-stale probed snapshot");
}

int main(void) {
  @autoreleasepool {
    test_invalid_inputs_rejected_without_enqueue();
    test_nonblocking_fifo_serial_shadow_and_completion();
    test_shadow_kinds_clear_ms_and_expired_secret_skip();
    test_concurrent_enqueue_preserves_shadow_and_fifo_order();
    test_probe_coalescing_staleness_and_write_snapshot_sync();
    test_probe_invalidation_fail_open_and_failed_write_stale();
    test_write_does_not_clobber_invalidation_during_apply();
    test_expiring_secret_timer_survives_failed_trailing_write();
    test_expiring_secret_timer_preserves_external_ordinary_text();
    test_concurrent_probe_and_write_stress();
    int failCount = atomic_load(&failed);
    if (failCount) {
      fprintf(stderr, "ios_pasteboard_test: %d check(s) failed\n", failCount);
      return 1;
    }
    printf("ios_pasteboard_test: all checks passed\n");
  }
  return 0;
}
