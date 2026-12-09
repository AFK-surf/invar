#ifndef INVAR_APPLE_SHARE_PICK_H
#define INVAR_APPLE_SHARE_PICK_H

#import <Foundation/Foundation.h>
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

#endif  // INVAR_APPLE_SHARE_PICK_H
