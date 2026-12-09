// Native Apple host regression tests for apple_share_pick.h:
// 1. Outgoing file shares (0-byte files, dotfiles, consecutive same-name & different-name non-clobber).
// 2. iOS share-extension inbox parsing (`share.json` `missing` preservation, unreadable file fallback, all-missing retention).
// 3. macOS pick & folder drop skip reporting (unreadable file, > limit file, unreadable subdir, `.DS_Store` ignored).
#import <Foundation/Foundation.h>
#import <assert.h>
#import <stdio.h>
#import <sys/stat.h>
#import "apple_share_pick.h"

int main(void) {
  @autoreleasepool {
    NSFileManager *fm = NSFileManager.defaultManager;
    NSString *tmp = [NSTemporaryDirectory() stringByAppendingPathComponent:
        [NSString stringWithFormat:@"invar-apple-share-pick-%@", NSUUID.UUID.UUIDString]];
    assert([fm createDirectoryAtPath:tmp withIntermediateDirectories:YES attributes:nil error:nil]);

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

    // Restore permissions so cleanup succeeds.
    chmod(deniedPath.fileSystemRepresentation, 0644);
    chmod(subDenied.fileSystemRepresentation, 0755);
    [fm removeItemAtPath:tmp error:nil];
    printf("PASS: apple_share_pick_test\n");
  }
  return 0;
}
