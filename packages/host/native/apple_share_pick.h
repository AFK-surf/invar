#ifndef INVAR_APPLE_SHARE_PICK_H
#define INVAR_APPLE_SHARE_PICK_H

#import <Foundation/Foundation.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

// Shared Apple (macOS + iOS) helpers for outgoing/incoming file sharing and macOS pick/drop skip reporting.

// Sanitizes a non-empty outgoing share filename while preserving valid dotfiles (e.g. `.gitignore`).
// Returns @"" when `raw` is empty so text-only shares stay text shares.
static inline NSString *mb_apple_sanitize_share_name(NSString *raw) {
  if (!raw || !raw.length) return @"";
  NSString *base = raw.lastPathComponent;
  if (!base.length) return @"file";
  NSMutableString *out = [NSMutableString stringWithCapacity:base.length];
  for (NSUInteger i = 0; i < base.length; i++) {
    unichar c = [base characterAtIndex:i];
    if (c == '/' || c == '\\' || c == ':' || c == '\0' || c == '\r' || c == '\n') {
      [out appendString:@"_"];
    } else {
      [out appendFormat:@"%C", c];
    }
  }
  NSString *trimmed = [out stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
  if (!trimmed.length || [trimmed isEqualToString:@"."] || [trimmed isEqualToString:@".."]) return @"file";
  return trimmed;
}

static inline BOOL mb_apple_write_all_fd(int fd, const uint8_t *buf, size_t len) {
  size_t off = 0;
  while (off < len) {
    ssize_t w = write(fd, buf + off, len - off);
    if (w < 0) {
      if (errno == EINTR) continue;
      return NO;
    }
    if (w == 0) return NO;
    off += (size_t)w;
  }
  return YES;
}

// Handles live on the UI thread. Only the staging queue touches descriptors and active directories.
// A queued block retains its stage after the handle has been consumed.
@interface MBAppleShareStage : NSObject
@property(nonatomic, copy) NSString *name;
@property(nonatomic, copy) NSString *path;
@property(nonatomic) int fd;
@property(atomic) BOOL failed;
@property(atomic) BOOL cancelled;
@end
@implementation MBAppleShareStage
@end

static inline dispatch_queue_t mb_apple_share_queue(void) {
  static dispatch_queue_t queue;
  static dispatch_once_t once;
  dispatch_once(&once, ^{ queue = dispatch_queue_create("dev.invar.share-stage", DISPATCH_QUEUE_SERIAL); });
  return queue;
}

static inline NSMutableDictionary<NSNumber *, MBAppleShareStage *> *mb_apple_share_streams(void) {
  static NSMutableDictionary *streams;
  if (!streams) streams = [NSMutableDictionary new];
  return streams;
}

static inline NSMutableSet<NSString *> *mb_apple_share_dirs(void) {
  static NSMutableSet *dirs;
  if (!dirs) dirs = [NSMutableSet new];
  return dirs;
}

static inline NSString *mb_apple_share_path(NSString *base, NSString *rawName) {
  NSString *file = mb_apple_sanitize_share_name(rawName);
  if (!base.length || !file.length) return nil;
  return [[base stringByAppendingPathComponent:NSUUID.UUID.UUIDString] stringByAppendingPathComponent:file];
}

static inline void mb_apple_share_prune(NSString *base) {
  NSFileManager *fm = NSFileManager.defaultManager;
  NSDate *cutoff = [NSDate dateWithTimeIntervalSinceNow:-86400];
  for (NSString *kid in [fm contentsOfDirectoryAtPath:base error:NULL]) {
    NSString *dir = [base stringByAppendingPathComponent:kid];
    if ([mb_apple_share_dirs() containsObject:dir]) continue;
    NSDate *mtime = [fm attributesOfItemAtPath:dir error:NULL][NSFileModificationDate];
    if (mtime && [mtime compare:cutoff] == NSOrderedAscending) [fm removeItemAtPath:dir error:NULL];
  }
}

static inline int mb_apple_share_open(NSString *path) {
  if (![NSFileManager.defaultManager createDirectoryAtPath:path.stringByDeletingLastPathComponent
                            withIntermediateDirectories:YES attributes:nil error:NULL]) return -1;
  return open(path.fileSystemRepresentation, O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0600);
}

static inline void mb_apple_share_remove(NSString *path) {
  [NSFileManager.defaultManager removeItemAtPath:path.stringByDeletingLastPathComponent error:NULL];
}

static inline int32_t mb_apple_share_stage_begin(NSString *base, NSString *rawName) {
  NSString *path = mb_apple_share_path(base, rawName);
  if (!path) return 0;
  MBAppleShareStage *stage = [MBAppleShareStage new];
  stage.path = path;
  stage.name = rawName;
  stage.fd = -1;
  NSMutableDictionary *streams = mb_apple_share_streams();
  static int32_t next;
  do { next = next == INT32_MAX ? 1 : next + 1; } while (streams[@(next)]);
  streams[@(next)] = stage;
  dispatch_async(mb_apple_share_queue(), ^{
    if (stage.cancelled) return;
    [mb_apple_share_dirs() addObject:path.stringByDeletingLastPathComponent];
    stage.fd = mb_apple_share_open(path);
    if (stage.fd < 0) stage.failed = YES;
    mb_apple_share_prune(base);
  });
  return next;
}

static inline int32_t mb_apple_share_stage_append(int32_t handle, const void *bytes, size_t len) {
  MBAppleShareStage *stage = mb_apple_share_streams()[@(handle)];
  if (!stage || stage.failed || stage.cancelled || (len && !bytes)) return 0;
  if (len) {
    NSData *chunk = [NSData dataWithBytes:bytes length:len];
    dispatch_async(mb_apple_share_queue(), ^{
      if (!stage.cancelled && !stage.failed && !mb_apple_write_all_fd(stage.fd, chunk.bytes, chunk.length))
        stage.failed = YES;
    });
  }
  return 1;
}

typedef void (^MBAppleShareCompletion)(NSString *path, NSString *name);

static inline int32_t mb_apple_share_stage_finish_async(int32_t handle, MBAppleShareCompletion completion) {
  MBAppleShareStage *stage = mb_apple_share_streams()[@(handle)];
  if (!stage) return 0;
  [mb_apple_share_streams() removeObjectForKey:@(handle)];
  stage.cancelled = completion == nil;
  dispatch_async(mb_apple_share_queue(), ^{
    if (stage.fd >= 0 && close(stage.fd) != 0) stage.failed = YES;
    NSString *dir = stage.path.stringByDeletingLastPathComponent;
    [mb_apple_share_dirs() removeObject:dir];
    NSString *path = stage.failed || stage.cancelled ? nil : stage.path;
    if (!path) mb_apple_share_remove(stage.path);
    else [NSFileManager.defaultManager setAttributes:@{NSFileModificationDate : [NSDate date]} ofItemAtPath:dir error:NULL];
    if (completion) dispatch_async(dispatch_get_main_queue(), ^{ completion(path, stage.name); });
  });
  return 1;
}

static inline void mb_apple_share_stage_end(int32_t handle) {
  mb_apple_share_stage_finish_async(handle, nil);
}

// The original whole-file API needs its URL synchronously.
static inline NSString *mb_apple_stage_share_file(NSString *base, NSString *rawName, const void *bytes, size_t len) {
  NSString *path = mb_apple_share_path(base, rawName);
  if (!path) return nil;
  int fd = mb_apple_share_open(path);
  BOOL ok = fd >= 0 && mb_apple_write_all_fd(fd, bytes, bytes ? len : 0);
  if (fd >= 0 && close(fd) != 0) ok = NO;
  if (!ok) { mb_apple_share_remove(path); return nil; }
  dispatch_async(mb_apple_share_queue(), ^{ mb_apple_share_prune(base); });
  return path;
}

// Parses an iOS share-extension inbox directory (`dir` + parsed `share.json` dictionary `said`), loading every file
// into `outFilesData` and preserving both `said[@"missing"]` and any inbox file that could not be read.
// Returns nil only when text, files, and missing are all empty.
static inline NSDictionary *mb_ios_build_shared_in_payload(NSURL *dir, NSDictionary *said,
                                                           NSMutableArray<NSData *> *outFilesData) {
  if (![said isKindOfClass:NSDictionary.class]) return nil;
  NSMutableArray<NSDictionary *> *files = [NSMutableArray new];
  NSMutableArray<NSString *> *missing = [NSMutableArray new];
  id rawMissing = said[@"missing"];
  if ([rawMissing isKindOfClass:NSArray.class]) {
    for (id item in (NSArray *)rawMissing) {
      if ([item isKindOfClass:NSString.class] && [(NSString *)item length] > 0) {
        [missing addObject:(NSString *)item];
      }
    }
  }
  id rawFiles = said[@"files"];
  if ([rawFiles isKindOfClass:NSArray.class]) {
    for (id item in (NSArray *)rawFiles) {
      if (![item isKindOfClass:NSDictionary.class]) continue;
      NSDictionary *f = (NSDictionary *)item;
      NSString *name = ([f[@"name"] isKindOfClass:NSString.class] && [f[@"name"] length] > 0) ? f[@"name"] : @"file";
      NSString *rel = [f[@"path"] isKindOfClass:NSString.class] ? f[@"path"] : nil;
      if (!rel.length || [rel containsString:@"/"] || [rel containsString:@"\\"] || [rel isEqualToString:@"."] ||
          [rel isEqualToString:@".."]) {
        [missing addObject:name];
        continue;
      }
      NSData *d = [NSData dataWithContentsOfURL:[dir URLByAppendingPathComponent:rel]];
      if (!d) {
        [missing addObject:name];
        continue;
      }
      [outFilesData addObject:d];
      [files addObject:@{
        @"name" : name,
        @"type" : [f[@"type"] isKindOfClass:NSString.class] ? f[@"type"] : @"",
        @"size" : @(d.length),
      }];
    }
  }
  NSString *text = [said[@"text"] isKindOfClass:NSString.class] ? said[@"text"] : @"";
  if (!text.length && !files.count && !missing.count) return nil;
  NSMutableDictionary *out = [@{@"text" : text} mutableCopy];
  if (files.count) out[@"files"] = files;
  if (missing.count) out[@"missing"] = missing;
  if ([said[@"title"] isKindOfClass:NSString.class] && [said[@"title"] length] > 0) out[@"title"] = said[@"title"];
  return out;
}

typedef struct {
  BOOL ok;
  BOOL staged;  // YES -> file held at *outPath (0 bytes in RAM); NO -> inline bytes in *outData
  BOOL owned;   // YES -> *outPath is a temporary staged file owned by caller (unlink on release)
  uint64_t size;
} MBIosPickOutcome;

// Reads or stages a picked file URL on iOS with strict RAM & size bounds:
// - `holdAll` (`hold=true, by_path=true`): NEVER buffers the whole file in RAM regardless of size or whether
//   `stat()` reports a regular-file size. Regular files clone via APFS `copyItemAtURL` when `copyToTmp` (or
//   reference `u.path` directly when `!copyToTmp`); unknown-size streams (e.g. virtual providers/pipes) stream
//   directly to `stageDir/stageName` in 64 KiB chunks, failing closed if `> maxLimit`.
// - `hold && !holdAll`: known-size files `> wholeLimit` stage without RAM read; unknown-size streams buffer up
//   to `wholeLimit` and spill seamlessly to `stageDir/stageName` past `wholeLimit`, failing closed if `> maxLimit`.
// - `!hold`: bounded 64 KiB read up to `maxLimit`, failing closed on overflow.
static inline MBIosPickOutcome mb_ios_read_or_stage_url(NSURL *u, NSString *stageDir, NSString *stageName,
                                                        uint64_t wholeLimit, uint64_t maxLimit, BOOL hold,
                                                        BOOL holdAll, BOOL copyToTmp,
                                                        NSData *__autoreleasing *outData,
                                                        NSString *__autoreleasing *outPath) {
  if (outData) *outData = nil;
  if (outPath) *outPath = nil;
  MBIosPickOutcome res = {NO, NO, NO, 0};
  if (!u || !u.isFileURL) return res;
  const char *fs = u.fileSystemRepresentation;
  if (!fs || !*fs) return res;

  struct stat st;
  BOOL statOk = (stat(fs, &st) == 0);
  if (statOk && S_ISDIR(st.st_mode)) return res;
  BOOL hasSize = (statOk && S_ISREG(st.st_mode) && st.st_size >= 0);
  uint64_t fsize = hasSize ? (uint64_t)st.st_size : 0;
  if (hasSize && fsize > maxLimit) return res;

  NSFileManager *fm = NSFileManager.defaultManager;
  NSString *dstPath = (stageDir.length && stageName.length) ? [stageDir stringByAppendingPathComponent:stageName] : nil;

  // Fast path: known-size regular file that should be held (either holdAll or > wholeLimit).
  if (hasSize && (holdAll || (hold && fsize > wholeLimit))) {
    if (!copyToTmp) {
      if (access(fs, R_OK) != 0) return res;
      if (outPath) *outPath = u.path;
      res.ok = YES;
      res.staged = YES;
      res.owned = NO;
      res.size = fsize;
      return res;
    }
    if (!dstPath.length) return res;
    if (![fm createDirectoryAtPath:stageDir withIntermediateDirectories:YES attributes:nil error:nil]) return res;
    unlink(dstPath.fileSystemRepresentation);
    if (![fm copyItemAtURL:u toURL:[NSURL fileURLWithPath:dstPath] error:nil]) return res;
    struct stat dstSt;
    if (stat(dstPath.fileSystemRepresentation, &dstSt) != 0 || !S_ISREG(dstSt.st_mode) || dstSt.st_size < 0 ||
        (uint64_t)dstSt.st_size > maxLimit) {
      unlink(dstPath.fileSystemRepresentation);
      return res;
    }
    if (outPath) *outPath = dstPath;
    res.ok = YES;
    res.staged = YES;
    res.owned = YES;
    res.size = (uint64_t)dstSt.st_size;
    return res;
  }

  // Fast path: known-size regular file for inline read (!holdAll && (!hold || fsize <= wholeLimit)).
  // Keep NSDataReadingMappedIfSafe (clean mmap pages, avoiding dirty heap copies for large non-hold picks),
  // verifying final mapped length against maxLimit (and falling through to streaming/spill if it grew past wholeLimit).
  if (hasSize) {
    NSData *mapped = [NSData dataWithContentsOfURL:u options:NSDataReadingMappedIfSafe error:nil];
    if (!mapped || (uint64_t)mapped.length > maxLimit) return res;
    if (!(hold && (uint64_t)mapped.length > wholeLimit)) {
      if (outData) *outData = mapped;
      res.ok = YES;
      res.staged = NO;
      res.owned = NO;
      res.size = (uint64_t)mapped.length;
      return res;
    }
  }

  // Unified bounded 64 KiB streaming path: covers unknown-size streams (all modes) and files that grew past
  // wholeLimit between stat and map.
  int inFd = open(fs, O_RDONLY);
  if (inFd < 0) return res;

  int dstFd = -1;
  NSMutableData *mem = nil;
  if (holdAll) {
    if (!dstPath.length || ![fm createDirectoryAtPath:stageDir withIntermediateDirectories:YES attributes:nil error:nil]) {
      close(inFd);
      return res;
    }
    unlink(dstPath.fileSystemRepresentation);
    dstFd = open(dstPath.fileSystemRepresentation, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (dstFd < 0) {
      close(inFd);
      return res;
    }
  } else {
    NSUInteger initCap = (hasSize && fsize <= wholeLimit && fsize <= (1ull << 20)) ? (NSUInteger)fsize : 0;
    mem = initCap ? [NSMutableData dataWithCapacity:initCap] : [NSMutableData new];
  }

  uint8_t buf[65536];
  uint64_t total = 0;
  BOOL ioOk = YES;
  for (;;) {
    ssize_t r = read(inFd, buf, sizeof buf);
    if (r < 0) {
      if (errno == EINTR) continue;
      ioOk = NO;
      break;
    }
    if (r == 0) break;
    if (total > maxLimit || (uint64_t)r > maxLimit - total) {
      ioOk = NO;
      break;
    }
    total += (uint64_t)r;
    if (dstFd < 0 && hold && total > wholeLimit) {
      if (!dstPath.length || ![fm createDirectoryAtPath:stageDir withIntermediateDirectories:YES attributes:nil error:nil]) {
        ioOk = NO;
        break;
      }
      unlink(dstPath.fileSystemRepresentation);
      dstFd = open(dstPath.fileSystemRepresentation, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
      if (dstFd < 0) {
        ioOk = NO;
        break;
      }
      if (mem.length > 0 && !mb_apple_write_all_fd(dstFd, (const uint8_t *)mem.bytes, mem.length)) {
        ioOk = NO;
        break;
      }
      mem = nil;
    }
    if (dstFd >= 0) {
      if (!mb_apple_write_all_fd(dstFd, buf, (size_t)r)) {
        ioOk = NO;
        break;
      }
    } else {
      [mem appendBytes:buf length:(NSUInteger)r];
    }
  }
  close(inFd);
  if (dstFd >= 0) close(dstFd);
  if (!ioOk) {
    if (dstFd >= 0 && dstPath.length) unlink(dstPath.fileSystemRepresentation);
    return res;
  }
  if (dstFd >= 0) {
    if (outPath) *outPath = dstPath;
    res.ok = YES;
    res.staged = YES;
    res.owned = YES;
    res.size = total;
    return res;
  }
  if (outData) *outData = mem ?: [NSData data];
  res.ok = YES;
  res.staged = NO;
  res.owned = NO;
  res.size = total;
  return res;
}

// Collects picked URLs on macOS, checking `stat` before mapping/reading and recording skipped unreadable or
// oversized items into `skipped` so callers can surface feedback to the user.
static inline void mb_mac_pick_collect_urls(NSArray<NSURL *> *urls, BOOL by_path, uint64_t max_bytes,
                                            NSMutableArray<NSString *> *names, NSMutableArray<NSData *> *datas,
                                            NSMutableArray<NSString *> *infos, NSMutableArray<NSString *> *skipped) {
  for (NSURL *u in urls) {
    NSString *label = u.lastPathComponent.length ? u.lastPathComponent : @"file";
    NSString *path = u.path;
    if (!path.length) {
      [skipped addObject:label];
      continue;
    }
    const char *fs = path.fileSystemRepresentation;
    struct stat st;
    if (!fs || stat(fs, &st) != 0 || !S_ISREG(st.st_mode) || access(fs, R_OK) != 0) {
      [skipped addObject:label];
      continue;
    }
    if (by_path) {
      [names addObject:label];
      [datas addObject:[NSData data]];
      [infos addObject:[NSString stringWithFormat:@"0\t%llu\t%@", (unsigned long long)st.st_size, path]];
      continue;
    }
    if ((uint64_t)st.st_size > max_bytes) {
      [skipped addObject:label];
      continue;
    }
    NSData *d = [NSData dataWithContentsOfURL:u options:NSDataReadingMappedIfSafe error:nil];
    if (!d || (uint64_t)d.length > max_bytes) {
      [skipped addObject:label];
      continue;
    }
    [names addObject:label];
    [datas addObject:d];
  }
}

// Walks dropped files and folders on macOS, ignoring Finder's `.DS_Store`, preserving folder entries ending in `/`,
// and recording every unreadable file, unreadable subdirectory, or oversized file (> `max_bytes`) in `skipped`.
static inline void mb_mac_drop_collect_urls(NSArray<NSURL *> *urls, uint64_t max_bytes,
                                            NSMutableArray<NSString *> *names, NSMutableArray<NSData *> *datas,
                                            NSMutableArray<NSString *> *skipped) {
  NSFileManager *fm = [NSFileManager defaultManager];
  void (^one)(NSURL *, NSString *) = ^(NSURL *u, NSString *name) {
    NSNumber *dir = nil;
    [u getResourceValue:&dir forKey:NSURLIsDirectoryKey error:nil];
    if (dir.boolValue) {
      const char *fs = u.path.fileSystemRepresentation;
      if (!fs || access(fs, R_OK | X_OK) != 0) {
        [skipped addObject:name];
        return;
      }
      [names addObject:[name stringByAppendingString:@"/"]];
      [datas addObject:[NSData data]];
      return;
    }
    if ([u.lastPathComponent isEqualToString:@".DS_Store"]) return;
    const char *fs = u.path.fileSystemRepresentation;
    struct stat st;
    if (!fs || stat(fs, &st) != 0 || !S_ISREG(st.st_mode) || access(fs, R_OK) != 0 || (uint64_t)st.st_size > max_bytes) {
      [skipped addObject:name];
      return;
    }
    NSData *d = [NSData dataWithContentsOfURL:u options:NSDataReadingMappedIfSafe error:nil];
    if (!d || (uint64_t)d.length > max_bytes) {
      [skipped addObject:name];
      return;
    }
    [names addObject:name];
    [datas addObject:d];
  };
  for (NSURL *u in urls) {
    NSString *top = u.lastPathComponent.length ? u.lastPathComponent : @"file";
    one(u, top);
    NSNumber *dir = nil;
    [u getResourceValue:&dir forKey:NSURLIsDirectoryKey error:nil];
    if (!dir.boolValue) continue;
    const char *topFs = u.path.fileSystemRepresentation;
    if (!topFs || access(topFs, R_OK | X_OK) != 0) continue;
    NSString *base = u.URLByStandardizingPath.path;
    NSDirectoryEnumerator *walk = [fm enumeratorAtURL:u
                           includingPropertiesForKeys:@[ NSURLIsDirectoryKey ]
                                              options:0
                                         errorHandler:^BOOL(NSURL *eu, NSError *err) {
                                           (void)err;
                                           NSString *ep = eu.URLByStandardizingPath.path;
                                           NSString *rel = (ep && base && [ep hasPrefix:base])
                                                               ? [top stringByAppendingString:[ep substringFromIndex:base.length]]
                                                               : (eu.lastPathComponent ?: @"file");
                                           if (rel.length && ![skipped containsObject:rel]) [skipped addObject:rel];
                                           return YES;
                                         }];
    for (NSURL *v in walk) {
      NSString *path = v.URLByStandardizingPath.path;
      if (!path || !base || ![path hasPrefix:base]) continue;
      one(v, [top stringByAppendingString:[path substringFromIndex:base.length]]);
    }
  }
}

// Collects picked directories on macOS (`PickKind::Folder`, kind == 4) in O(1):
// validates `S_ISDIR` + `R_OK|X_OK` with zero recursive traversal and zero file bytes read, returning `"0\t0\t<path>"`
// in `infos`, empty `NSData` in `datas`, and folder basename (or `"/"`) in `names`. Non-directories and unreadable
// directories are recorded in `skipped`.
static inline void mb_mac_pick_collect_folders(NSArray<NSURL *> *urls, NSMutableArray<NSString *> *names,
                                               NSMutableArray<NSData *> *datas, NSMutableArray<NSString *> *infos,
                                               NSMutableArray<NSString *> *skipped) {
  for (NSURL *u in urls) {
    NSString *path = u.path;
    while (path.length > 1 && [path hasSuffix:@"/"]) {
      path = [path substringToIndex:path.length - 1];
    }
    NSString *label = path.lastPathComponent.length ? path.lastPathComponent : (path.length ? path : @"folder");
    if (!path.length) {
      [skipped addObject:label];
      continue;
    }
    const char *fs = path.fileSystemRepresentation;
    struct stat st;
    if (!fs || stat(fs, &st) != 0 || !S_ISDIR(st.st_mode) || access(fs, R_OK | X_OK) != 0) {
      [skipped addObject:label];
      continue;
    }
    [names addObject:label];
    [datas addObject:[NSData data]];
    [infos addObject:[NSString stringWithFormat:@"0\t0\t%@", path]];
  }
}

#endif  // INVAR_APPLE_SHARE_PICK_H
