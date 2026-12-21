// Native Apple host regression tests for apple_share_pick.h:
// 1. Outgoing file shares (0-byte files, dotfiles, consecutive same-name & different-name non-clobber).
// 2. iOS share-extension inbox parsing (`share.json` `missing` preservation, unreadable file fallback, all-missing retention).
// 3. macOS pick & folder drop skip reporting (unreadable file, > limit file, unreadable subdir, `.DS_Store` ignored).
#import <Foundation/Foundation.h>
#import <assert.h>
#import <stdio.h>
#import <sys/stat.h>
#import "apple_share_pick.h"

static NSString *finish_stream(int32_t handle, NSString *expectedName) {
  __block BOOL done = NO;
  __block NSString *result = nil;
  assert(mb_apple_share_stage_finish_async(handle, ^(NSString *path, NSString *name) {
    assert(NSThread.isMainThread && [name isEqualToString:expectedName]);
    result = path;
    done = YES;
  }));
  assert(!done && !mb_apple_share_stage_append(handle, NULL, 0));
  NSDate *limit = [NSDate dateWithTimeIntervalSinceNow:5];
  while (!done && limit.timeIntervalSinceNow > 0)
    [NSRunLoop.mainRunLoop runMode:NSDefaultRunLoopMode beforeDate:limit];
  assert(done);
  return result;
}

int main(void) {
  @autoreleasepool {
    NSFileManager *fm = NSFileManager.defaultManager;
    NSString *tmp = [NSTemporaryDirectory() stringByAppendingPathComponent:
        [NSString stringWithFormat:@"invar-apple-share-pick-%@", NSUUID.UUID.UUIDString]];
    assert([fm createDirectoryAtPath:tmp withIntermediateDirectories:YES attributes:nil error:nil]);

    NSString *streams = [tmp stringByAppendingPathComponent:@"streams"];
    int32_t first = mb_apple_share_stage_begin(streams, @".profile");
    dispatch_sync(mb_apple_share_queue(), ^{});
    NSString *activeDir = mb_apple_share_streams()[@(first)].path.stringByDeletingLastPathComponent;
    NSString *stale = [streams stringByAppendingPathComponent:@"stale"];
    assert([fm createDirectoryAtPath:stale withIntermediateDirectories:NO attributes:nil error:NULL]);
    NSDictionary *aged = @{NSFileModificationDate: [NSDate dateWithTimeIntervalSinceNow:-90000]};
    assert([fm setAttributes:aged ofItemAtPath:activeDir error:NULL]);
    assert([fm setAttributes:aged ofItemAtPath:stale error:NULL]);
    int32_t second = mb_apple_share_stage_begin(streams, @".profile");
    dispatch_sync(mb_apple_share_queue(), ^{});
    assert([fm fileExistsAtPath:activeDir] && ![fm fileExistsAtPath:stale]);
    assert(first && second && first != second);
    assert(mb_apple_share_stage_append(first, "a", 1));
    assert(mb_apple_share_stage_append(first, "bc", 2));
    assert(mb_apple_share_stage_append(second, NULL, 0));
    NSString *joined = finish_stream(first, @".profile");
    assert([joined.lastPathComponent isEqualToString:@".profile"]);
    assert([[NSData dataWithContentsOfFile:joined] isEqualToData:[@"abc" dataUsingEncoding:NSUTF8StringEncoding]]);
    NSString *zeroPath = finish_stream(second, @".profile");
    assert([fm fileExistsAtPath:zeroPath] && [NSData dataWithContentsOfFile:zeroPath].length == 0);
    int32_t cancelled = mb_apple_share_stage_begin(streams, @"cancel");
    assert(mb_apple_share_stage_append(cancelled, "x", 1));
    mb_apple_share_stage_end(cancelled);
    assert(!mb_apple_share_stage_finish_async(cancelled, nil));
    dispatch_sync(mb_apple_share_queue(), ^{});
    int32_t invalid = mb_apple_share_stage_begin(joined, @"invalid");
    assert(invalid && !finish_stream(invalid, @"invalid"));
    assert([fm contentsOfDirectoryAtPath:streams error:NULL].count == 2);

    // 1. Outgoing share: consecutive same-name, 0-byte, and dotfile.
    NSString *shareBase = [tmp stringByAppendingPathComponent:@"shared"];
    NSString *p1 = mb_apple_stage_share_file(shareBase, @"report.txt", "FIRST", 5);
    NSString *p2 = mb_apple_stage_share_file(shareBase, @"report.txt", "SECOND", 6);
    assert(p1 && p2 && ![p1 isEqualToString:p2]);
    assert([[NSString stringWithContentsOfFile:p1 encoding:NSUTF8StringEncoding error:nil] isEqualToString:@"FIRST"]);
    assert([[NSString stringWithContentsOfFile:p2 encoding:NSUTF8StringEncoding error:nil] isEqualToString:@"SECOND"]);

    NSString *pZero = mb_apple_stage_share_file(shareBase, @"empty.txt", NULL, 0);
    assert(pZero && [pZero.lastPathComponent isEqualToString:@"empty.txt"]);
    NSData *zeroData = [NSData dataWithContentsOfFile:pZero];
    assert(zeroData && zeroData.length == 0);

    NSString *pDot = mb_apple_stage_share_file(shareBase, @".gitignore", "dist/\n", 6);
    assert(pDot && [pDot.lastPathComponent isEqualToString:@".gitignore"]);
    assert([[NSString stringWithContentsOfFile:pDot encoding:NSUTF8StringEncoding error:nil] isEqualToString:@"dist/\n"]);
    assert([mb_apple_sanitize_share_name(@"") isEqualToString:@""]);

    // 2. iOS share.json missing preservation & unreadable inbox file fallback.
    NSURL *inbox = [NSURL fileURLWithPath:[tmp stringByAppendingPathComponent:@"inbox"] isDirectory:YES];
    assert([fm createDirectoryAtURL:inbox withIntermediateDirectories:YES attributes:nil error:nil]);
    assert([@"hello" writeToURL:[inbox URLByAppendingPathComponent:@"0-ok.txt"] atomically:YES encoding:NSUTF8StringEncoding error:nil]);
    NSDictionary *said = @{
      @"text" : @"",
      @"files" : @[
        @{@"name" : @"ok.txt", @"type" : @"text/plain", @"path" : @"0-ok.txt"},
        @{@"name" : @"gone.bin", @"type" : @"application/octet-stream", @"path" : @"1-gone.bin"},
      ],
      @"missing" : @[ @"huge.mov" ],
    };
    NSMutableArray<NSData *> *loaded = [NSMutableArray new];
    NSDictionary *payload = mb_ios_build_shared_in_payload(inbox, said, loaded);
    assert(payload != nil);
    assert(loaded.count == 1 && loaded[0].length == 5);
    NSArray *files = payload[@"files"];
    NSArray *missing = payload[@"missing"];
    assert(files.count == 1 && [files[0][@"name"] isEqualToString:@"ok.txt"]);
    assert(missing.count == 2 && [missing containsObject:@"huge.mov"] && [missing containsObject:@"gone.bin"]);

    // All-missing share (empty text, 0 readable files, 1 missing) must NOT be dropped.
    NSMutableArray<NSData *> *loaded2 = [NSMutableArray new];
    NSDictionary *onlyMissing = mb_ios_build_shared_in_payload(inbox, @{@"text" : @"", @"files" : @[], @"missing" : @[ @"too-big.mp4" ]}, loaded2);
    assert(onlyMissing != nil);
    assert([onlyMissing[@"missing"] count] == 1 && [onlyMissing[@"missing"][0] isEqualToString:@"too-big.mp4"]);

    // 3. macOS pick & folder drop skip reporting.
    NSString *dropRoot = [tmp stringByAppendingPathComponent:@"folder"];
    NSString *subDenied = [dropRoot stringByAppendingPathComponent:@"locked"];
    assert([fm createDirectoryAtPath:subDenied withIntermediateDirectories:YES attributes:nil error:nil]);
    NSString *goodPath = [dropRoot stringByAppendingPathComponent:@"good.txt"];
    NSString *bigPath = [dropRoot stringByAppendingPathComponent:@"big.bin"];
    NSString *deniedPath = [dropRoot stringByAppendingPathComponent:@"secret.txt"];
    NSString *dsStore = [dropRoot stringByAppendingPathComponent:@".DS_Store"];
    assert([@"ok" writeToFile:goodPath atomically:YES encoding:NSUTF8StringEncoding error:nil]);
    assert([@"0123456789abcdef" writeToFile:bigPath atomically:YES encoding:NSUTF8StringEncoding error:nil]);
    assert([@"no" writeToFile:deniedPath atomically:YES encoding:NSUTF8StringEncoding error:nil]);
    assert([@"ds" writeToFile:dsStore atomically:YES encoding:NSUTF8StringEncoding error:nil]);
    assert(chmod(deniedPath.fileSystemRepresentation, 0) == 0);
    assert(chmod(subDenied.fileSystemRepresentation, 0) == 0);

    // Pick (with max_bytes = 8 so big.bin (16 bytes) exceeds limit, secret.txt is unreadable).
    NSMutableArray *pNames = [NSMutableArray new], *pDatas = [NSMutableArray new], *pInfos = [NSMutableArray new];
    NSMutableArray<NSString *> *pSkipped = [NSMutableArray new];
    mb_mac_pick_collect_urls(@[
      [NSURL fileURLWithPath:goodPath],
      [NSURL fileURLWithPath:bigPath],
      [NSURL fileURLWithPath:deniedPath],
    ], NO, 8, pNames, pDatas, pInfos, pSkipped);
    assert(pNames.count == 1 && [pNames[0] isEqualToString:@"good.txt"]);
    assert(pSkipped.count == 2 && [pSkipped containsObject:@"big.bin"] && [pSkipped containsObject:@"secret.txt"]);

    // Folder drop (with max_bytes = 8).
    NSMutableArray *dNames = [NSMutableArray new], *dDatas = [NSMutableArray new];
    NSMutableArray<NSString *> *dSkipped = [NSMutableArray new];
    mb_mac_drop_collect_urls(@[ [NSURL fileURLWithPath:dropRoot] ], 8, dNames, dDatas, dSkipped);
    assert([dNames containsObject:@"folder/"]);
    assert([dNames containsObject:@"folder/good.txt"]);
    assert(![dNames containsObject:@"folder/.DS_Store"]);
    assert(![dSkipped containsObject:@"folder/.DS_Store"]);
    assert([dSkipped containsObject:@"folder/big.bin"]);
    assert([dSkipped containsObject:@"folder/secret.txt"]);
    assert([dSkipped containsObject:@"folder/locked"]);

    // Folder pick (PickKind::Folder): always O(1) directory metadata/path (zero recursive walk), skipping regular files
    // and unreadable directories and normalizing trailing slashes.
    NSMutableArray *fNames = [NSMutableArray new], *fDatas = [NSMutableArray new], *fInfos = [NSMutableArray new];
    NSMutableArray<NSString *> *fSkipped = [NSMutableArray new];
    NSString *dropRootTrailing = [dropRoot stringByAppendingString:@"/"];
    mb_mac_pick_collect_folders(@[
      [NSURL fileURLWithPath:dropRootTrailing],
      [NSURL fileURLWithPath:goodPath],
      [NSURL fileURLWithPath:subDenied],
    ], fNames, fDatas, fInfos, fSkipped);
    assert(fNames.count == 1 && [fNames[0] isEqualToString:@"folder"]);
    assert(fDatas.count == 1 && [fDatas[0] length] == 0);
    NSString *wantFolderInfo = [NSString stringWithFormat:@"0\t0\t%@", dropRoot];
    assert(fInfos.count == 1 && [fInfos[0] isEqualToString:wantFolderInfo]);
    assert([fSkipped containsObject:@"good.txt"] && [fSkipped containsObject:@"locked"]);

    // Restore permissions so cleanup succeeds.
    chmod(deniedPath.fileSystemRepresentation, 0644);
    chmod(subDenied.fileSystemRepresentation, 0755);

    // 4. iOS bounded pick staging (mb_ios_read_or_stage_url):
    //    - holdAll=YES stages 0-byte, small, and large regular files with 0 RAM inline bytes (both copyToTmp=YES/NO).
    //    - holdAll=YES & hold=YES stream unknown-size POSIX FIFO without whole-file RAM OOM and fail closed > maxLimit.
    NSString *iosStage = [tmp stringByAppendingPathComponent:@"ios-staged"];
    NSString *iosZero = [tmp stringByAppendingPathComponent:@"z.bin"];
    NSString *iosSmall = [tmp stringByAppendingPathComponent:@"s.bin"];
    NSString *iosMed = [tmp stringByAppendingPathComponent:@"m.bin"];
    NSString *iosHuge = [tmp stringByAppendingPathComponent:@"h.bin"];
    assert([[NSData data] writeToFile:iosZero atomically:YES]);
    assert([@"hello" writeToFile:iosSmall atomically:YES encoding:NSUTF8StringEncoding error:nil]);
    NSMutableData *medBytes = [NSMutableData dataWithLength:32];
    memset(medBytes.mutableBytes, 'M', 32);
    assert([medBytes writeToFile:iosMed atomically:YES]);
    NSMutableData *hugeBytes = [NSMutableData dataWithLength:96];
    memset(hugeBytes.mutableBytes, 'H', 96);
    assert([hugeBytes writeToFile:iosHuge atomically:YES]);

    // 4a. holdAll=YES, copyToTmp=YES: 0-byte and small files stage with inlineData==nil and owned==YES.
    NSData *dOut = nil;
    NSString *pOut = nil;
    MBIosPickOutcome r0 = mb_ios_read_or_stage_url([NSURL fileURLWithPath:iosZero], iosStage, @"held-0", 16, 64, YES, YES, YES, &dOut, &pOut);
    assert(r0.ok && r0.staged && r0.owned && r0.size == 0 && dOut == nil && pOut.length > 0);
    assert(unlink(pOut.fileSystemRepresentation) == 0);

    MBIosPickOutcome rs = mb_ios_read_or_stage_url([NSURL fileURLWithPath:iosSmall], iosStage, @"held-s", 16, 64, YES, YES, YES, &dOut, &pOut);
    assert(rs.ok && rs.staged && rs.owned && rs.size == 5 && dOut == nil && pOut.length > 0);
    assert([[NSString stringWithContentsOfFile:pOut encoding:NSUTF8StringEncoding error:nil] isEqualToString:@"hello"]);
    assert(unlink(pOut.fileSystemRepresentation) == 0);

    // 4b. holdAll=YES, copyToTmp=NO: zero-copy reference (owned==NO).
    MBIosPickOutcome rnc = mb_ios_read_or_stage_url([NSURL fileURLWithPath:iosSmall], iosStage, @"held-nc", 16, 64, YES, YES, NO, &dOut, &pOut);
    assert(rnc.ok && rnc.staged && !rnc.owned && rnc.size == 5 && [pOut isEqualToString:iosSmall]);

    // 4c. Regular file > maxLimit rejected before any copy/read.
    MBIosPickOutcome rh = mb_ios_read_or_stage_url([NSURL fileURLWithPath:iosHuge], iosStage, @"held-h", 16, 64, YES, YES, YES, &dOut, &pOut);
    assert(!rh.ok && !rh.staged && dOut == nil && pOut == nil);

    // 4d. Legacy hold=YES, holdAll=NO: small stays inline, medium (> wholeLimit=16) stages.
    MBIosPickOutcome rlSmall = mb_ios_read_or_stage_url([NSURL fileURLWithPath:iosSmall], iosStage, @"held-ls", 16, 64, YES, NO, YES, &dOut, &pOut);
    assert(rlSmall.ok && !rlSmall.staged && rlSmall.size == 5 && dOut.length == 5 && pOut == nil);
    MBIosPickOutcome rlMed = mb_ios_read_or_stage_url([NSURL fileURLWithPath:iosMed], iosStage, @"held-lm", 16, 64, YES, NO, YES, &dOut, &pOut);
    assert(rlMed.ok && rlMed.staged && rlMed.owned && rlMed.size == 32 && dOut == nil && pOut.length > 0);
    assert(unlink(pOut.fileSystemRepresentation) == 0);

    // 4e. Unknown-size POSIX FIFO (`!S_ISREG` => hasSize=NO):
    //     - holdAll=YES streams small (10 B) directly to staged file with 0 RAM buffering.
    //     - hold=YES, holdAll=NO spills 24 B (> wholeLimit=16) to staged file.
    //     - holdAll=YES rejects 80 B (> maxLimit=64) and unlinks partial temp file.
    NSString *fifoPath = [tmp stringByAppendingPathComponent:@"stream.fifo"];
    assert(mkfifo(fifoPath.fileSystemRepresentation, 0600) == 0);
    void (^feedFifo)(NSData *) = ^(NSData *payload) {
      dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        int wfd = open(fifoPath.fileSystemRepresentation, O_WRONLY);
        if (wfd >= 0) {
          if (payload.length > 0) (void)mb_apple_write_all_fd(wfd, (const uint8_t *)payload.bytes, payload.length);
          close(wfd);
        }
      });
    };
    feedFifo([@"0123456789" dataUsingEncoding:NSUTF8StringEncoding]);
    MBIosPickOutcome rf1 = mb_ios_read_or_stage_url([NSURL fileURLWithPath:fifoPath], iosStage, @"held-f1", 16, 64, YES, YES, YES, &dOut, &pOut);
    assert(rf1.ok && rf1.staged && rf1.owned && rf1.size == 10 && dOut == nil && pOut.length > 0);
    assert([[NSString stringWithContentsOfFile:pOut encoding:NSUTF8StringEncoding error:nil] isEqualToString:@"0123456789"]);
    assert(unlink(pOut.fileSystemRepresentation) == 0);

    NSMutableData *fifo24 = [NSMutableData dataWithLength:24];
    memset(fifo24.mutableBytes, 'S', 24);
    feedFifo(fifo24);
    MBIosPickOutcome rf2 = mb_ios_read_or_stage_url([NSURL fileURLWithPath:fifoPath], iosStage, @"held-f2", 16, 64, YES, NO, YES, &dOut, &pOut);
    assert(rf2.ok && rf2.staged && rf2.owned && rf2.size == 24 && dOut == nil && pOut.length > 0);
    assert([[NSData dataWithContentsOfFile:pOut] isEqualToData:fifo24]);
    assert(unlink(pOut.fileSystemRepresentation) == 0);

    NSMutableData *fifo80 = [NSMutableData dataWithLength:80];
    memset(fifo80.mutableBytes, 'X', 80);
    feedFifo(fifo80);
    MBIosPickOutcome rf3 = mb_ios_read_or_stage_url([NSURL fileURLWithPath:fifoPath], iosStage, @"held-f3", 16, 64, YES, YES, YES, &dOut, &pOut);
    assert(!rf3.ok && !rf3.staged && dOut == nil && pOut == nil);
    NSArray<NSString *> *leftoverStage = [fm contentsOfDirectoryAtPath:iosStage error:nil];
    assert(leftoverStage.count == 0);

    [fm removeItemAtPath:tmp error:nil];
    printf("PASS: apple_share_pick_test\n");
  }
  return 0;
}
