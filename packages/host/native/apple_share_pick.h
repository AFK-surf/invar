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

// Writes an outgoing shared file (including 0-byte files and dotfiles) into a unique per-share subdirectory under
// `baseDir` so consecutive same-name or different-name shares never clobber earlier recipients.
static inline NSString *mb_apple_stage_share_file(NSString *baseDir, NSString *rawName, const void *bytes, size_t len) {
  NSString *file = mb_apple_sanitize_share_name(rawName);
  if (!file.length) return nil;
  NSString *dir = [baseDir stringByAppendingPathComponent:NSUUID.UUID.UUIDString];
  NSError *err = nil;
  if (![NSFileManager.defaultManager createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:&err]) {
    return nil;
  }
  NSString *p = [dir stringByAppendingPathComponent:file];
  NSData *payload = (len > 0 && bytes) ? [NSData dataWithBytes:bytes length:len] : [NSData data];
  if (![payload writeToFile:p atomically:YES]) {
    [NSFileManager.defaultManager removeItemAtPath:dir error:nil];
    return nil;
  }
  // Prune stale outgoing share entries older than 24 hours without touching active consecutive shares.
  NSDate *cutoff = [NSDate dateWithTimeIntervalSinceNow:-86400.0];
  NSString *keepName = dir.lastPathComponent;
  NSArray<NSString *> *kids = [NSFileManager.defaultManager contentsOfDirectoryAtPath:baseDir error:nil];
  for (NSString *kid in kids) {
    if ([kid isEqualToString:keepName]) continue;
    NSString *full = [baseDir stringByAppendingPathComponent:kid];
    NSDictionary *attrs = [NSFileManager.defaultManager attributesOfItemAtPath:full error:nil];
    NSDate *mtime = attrs[NSFileModificationDate];
    if (mtime && [mtime compare:cutoff] == NSOrderedAscending) {
      [NSFileManager.defaultManager removeItemAtPath:full error:nil];
    }
  }
  return p;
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

// Collects picked directories on macOS (`PickKind::Folder`, kind == 4):
// - `by_path == YES`: O(1) metadata-only validation (`S_ISDIR` + `R_OK|X_OK`), returning `"0\t0\t<path>"` in `infos`
//   with empty `NSData` and folder basename in `names` (zero recursive host walk).
// - `by_path == NO`: validates top-level URLs are readable directories, then delegates recursive collection to
//   `mb_mac_drop_collect_urls` (matching `dropped_pick`: `"Folder/"`, `"Folder/sub/file.txt"`, omitting `.DS_Store`).
static inline void mb_mac_pick_collect_folders(NSArray<NSURL *> *urls, BOOL by_path, uint64_t max_bytes,
                                               NSMutableArray<NSString *> *names, NSMutableArray<NSData *> *datas,
                                               NSMutableArray<NSString *> *infos, NSMutableArray<NSString *> *skipped) {
  NSMutableArray<NSURL *> *validDirs = by_path ? nil : [NSMutableArray new];
  for (NSURL *u in urls) {
    NSString *rawPath = u.path;
    NSString *path = rawPath;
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
    if (by_path) {
      [names addObject:label];
      [datas addObject:[NSData data]];
      [infos addObject:[NSString stringWithFormat:@"0\t0\t%@", path]];
    } else {
      [validDirs addObject:[NSURL fileURLWithPath:path isDirectory:YES]];
    }
  }
  if (!by_path && validDirs.count > 0) {
    mb_mac_drop_collect_urls(validDirs, max_bytes, names, datas, skipped);
  }
}

#endif  // INVAR_APPLE_SHARE_PICK_H
