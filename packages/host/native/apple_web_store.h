// Browsers' partitions: their data stores, those kept on the device and their deletion (apple_web.h).
#pragma once

// The browsers' data (cookies, storage, cache): one store for those of a partition in a run (NativeView::browser's
// `partition`, "" the default), kept nowhere (non-persistent), none of another partition's, a page's (page_store), a
// site's (each its own), nor the system browser's. A partition let go of (browser_drop_partition) has its store
// cleared and forgotten: a browser opened with it after has a new one.
// A partition's browsers asked to keep it on the device (`persistent`, a named partition's alone) have a store of its
// own there, of an identifier made of its hash (browser_store_id), never the partition itself (macOS 14 / iOS 17;
// older systems keep it for the run alone, as the others); the persistent and the per-run store of a partition are two,
// kept under two keys ("\n" and the partition for the persistent one: a partition has no control character in it).
static NSMutableDictionary<NSString *, WKWebsiteDataStore *> *browser_stores;
// the stores kept on the device being deleted, by their identifiers' strings (browser_store_drop_id)
static NSMutableSet<NSString *> *browser_deleting;

static NSString *browser_store_key(NSString *partition, BOOL persistent) {
  return persistent ? [@"\n" stringByAppendingString:partition ?: @""] : (partition ?: @"");
}

// The identifier of `partition`'s store on the device: the SHA-256 of "invar-browser-partition\n" and its UTF-8 (as
// browser_settings.h's mb_browser_partition_hash names it on the other hosts), its first 16 bytes as an RFC 9562
// UUID of version 8 (one of a hash of a name of its own: SHA-256's, which version 5 is not).
static NSUUID *browser_store_id(NSString *partition) {
  NSMutableData *d = [[@"invar-browser-partition\n" dataUsingEncoding:NSUTF8StringEncoding] mutableCopy];
  [d appendData:[partition ?: @"" dataUsingEncoding:NSUTF8StringEncoding]];
  unsigned char h[CC_SHA256_DIGEST_LENGTH];
  CC_SHA256(d.bytes, (CC_LONG)d.length, h);
  h[6] = (unsigned char)((h[6] & 0x0F) | 0x80);
  h[8] = (unsigned char)((h[8] & 0x3F) | 0x80);
  return [[NSUUID alloc] initWithUUIDBytes:h];
}

static WKWebsiteDataStore *browser_store(NSString *partition, BOOL persistent) {
  if (!browser_stores) browser_stores = [NSMutableDictionary new];
  NSString *key = browser_store_key(partition, persistent);
  WKWebsiteDataStore *store = browser_stores[key];
  if (!store) {
    store = nil;
    if (persistent) {
      if (@available(macOS 14.0, iOS 17.0, *)) store = [WKWebsiteDataStore dataStoreForIdentifier:browser_store_id(partition)];
      else vlog(@"views: a browser's partition kept for the run alone (no store of an identifier before macOS 14 / iOS 17)");
    }
    if (!store) store = [WKWebsiteDataStore nonPersistentDataStore];
    browser_stores[key] = store;
  }
  return store;
}

// ---- a store kept on the device being deleted ----
// Each by its identifier's string (browser_store_id): being deleted (browser_deleting) from its drop till WebKit says
// it is gone, and kept so across runs by a tombstone, browser-partitions/<identifier>.drop in the app's Application
// Support (written at the drop, removed once it is gone, as the other hosts keep theirs), so that a
// run that ended before it was gone never takes it up again: a browser asked to keep such a partition has the run's
// store instead, and the deletion is taken up again (as the first browser of a run opens or a partition is dropped:
// browser_sweep). One deletion of an identifier under way at most (browser_deleting_now); a drop while it is under way
// counted (browser_drops_of), the deletion done again once it ends, as what it did may be what was before that drop.
static NSMutableSet<NSString *> *browser_deleting_now;
static NSMutableDictionary<NSString *, NSNumber *> *browser_drops_of;
// The folder the tombstones are kept in: the app's Application Support (its bundle's id, or its process's name where
// it has none, as WebKit keeps such a program's stores apart), browser-partitions (nil: none can be had).
static NSString *browser_tombstone_dir(void) {
  NSURL *base = [NSFileManager.defaultManager URLForDirectory:NSApplicationSupportDirectory
                                                     inDomain:NSUserDomainMask
                                            appropriateForURL:nil
                                                       create:YES
                                                        error:nil];
  NSString *app = NSBundle.mainBundle.bundleIdentifier.length ? NSBundle.mainBundle.bundleIdentifier
                                                              : NSProcessInfo.processInfo.processName;
  if (!app.length || [app containsString:@"/"] || [app hasPrefix:@"."]) return nil;
  return base ? [[base.path stringByAppendingPathComponent:app] stringByAppendingPathComponent:@"browser-partitions"] : nil;
}

static NSString *browser_tombstone_path(NSString *sid) {
  NSString *dir = browser_tombstone_dir();
  return dir ? [dir stringByAppendingPathComponent:[sid stringByAppendingString:@".drop"]] : nil;
}

// The identifiers whose tombstones are on the device.
static NSMutableSet<NSString *> *browser_tombstones(void) {
  NSMutableSet<NSString *> *out = [NSMutableSet new];
  NSString *dir = browser_tombstone_dir();
  for (NSString *name in dir ? [NSFileManager.defaultManager contentsOfDirectoryAtPath:dir error:nil] : @[]) {
    if (![name hasSuffix:@".drop"]) continue;
    NSString *sid = [name substringToIndex:name.length - 5];
    NSUUID *u = [[NSUUID alloc] initWithUUIDString:sid];
    if (u && [u.UUIDString isEqualToString:sid]) [out addObject:sid];
  }
  return out;
}

// `sid`'s tombstone written (on, before the drop goes on) or removed: whether it is as asked.
static BOOL browser_tombstone(NSString *sid, BOOL on) {
  NSString *path = browser_tombstone_path(sid);
  if (!path) return NO;
  if (!on) return unlink(path.fileSystemRepresentation) == 0 || errno == ENOENT;
  [NSFileManager.defaultManager createDirectoryAtPath:path.stringByDeletingLastPathComponent
                          withIntermediateDirectories:YES
                                           attributes:nil
                                                error:nil];
  int fd = open(path.fileSystemRepresentation, O_CREAT | O_WRONLY, 0600);
  return fd >= 0 && close(fd) == 0;
}

// Whether a browser keeping the store of identifier `sid` is open (other than `but`).
static BOOL browser_kept_open_id(NSString *sid, MBNative *but) {
  for (MBNative *o in views.allValues)
    if (o != but && o.kind == 5 && !o.closed && o.persistent && [browser_store_id(o.partition).UUIDString isEqualToString:sid])
      return YES;
  return NO;
}

static void browser_store_delete_id(NSString *sid);

// A deletion of `sid` ended (`gone`: WebKit said it is): no longer being deleted where it is gone and no drop came while
// it was under way (`drops` then); done again where one did; kept as being deleted, said, where it could not be.
static void browser_store_deleted(NSString *sid, NSUInteger drops, BOOL gone, NSError *e) {
  [browser_deleting_now removeObject:sid];
  if (gone && drops == browser_drops_of[sid].unsignedIntegerValue) {
    if (browser_tombstone(sid, NO)) {
      [browser_deleting removeObject:sid];
      vlog(@"views: a browser partition's store deleted from the device");
    } else {
      vlog(@"views: a browser partition's store deleted, its tombstone not: kept as being deleted");
    }
  } else if (gone) {
    if (!browser_kept_open_id(sid, nil)) browser_store_delete_id(sid);
  } else {
    vlog(@"views: a browser partition's store not deleted from the device (%@ %ld): kept as being deleted", e.domain,
         (long)e.code);
  }
}

// `sid`'s store, cleared (what its session still holds in memory, what an old browser wrote after the drop too: WebKit
// hands a store of the same identifier made after the deletion that session's data, not the device's), deleted from
// the device; tried again a while after where WebKit still holds it (a web view let go of a turn ago). `tries` left.
static void browser_store_remove(NSString *sid, NSUInteger drops, int tries) API_AVAILABLE(macos(14.0), ios(17.0)) {
  NSUUID *u = [[NSUUID alloc] initWithUUIDString:sid];
  @autoreleasepool {
    WKWebsiteDataStore *held = [WKWebsiteDataStore dataStoreForIdentifier:u];
    [held removeDataOfTypes:[WKWebsiteDataStore allWebsiteDataTypes]
              modifiedSince:[NSDate distantPast]
          completionHandler:^{
            dispatch_async(dispatch_get_main_queue(), ^{
              [WKWebsiteDataStore removeDataStoreForIdentifier:u
                                             completionHandler:^(NSError *e) {
                                               if (!e || tries <= 1) {
                                                 browser_store_deleted(sid, drops, !e, e);
                                                 return;
                                               }
                                               dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 500 * NSEC_PER_MSEC),
                                                              dispatch_get_main_queue(), ^{
                                                                browser_store_remove(sid, drops, tries - 1);
                                                              });
                                             }];
            });
          }];
  }
}

// The store of identifier `sid` deleted from the device, unless a deletion of it is under way already.
static void browser_store_delete_id(NSString *sid) {
  if (!browser_deleting_now) browser_deleting_now = [NSMutableSet new];
  if ([browser_deleting_now containsObject:sid]) return;
  if (@available(macOS 14.0, iOS 17.0, *)) {
    [browser_deleting_now addObject:sid];
    // (WebKit's store of identifiers made ready first: one deleted in a process that had no data store yet crashed
    // WebKit's IO queue, seen on macOS 27)
    static WKWebsiteDataStore *ready;
    if (!ready) ready = [WKWebsiteDataStore nonPersistentDataStore];
    browser_store_remove(sid, browser_drops_of[sid].unsignedIntegerValue, 10);
  } else {
    // (none kept on the device before macOS 14 / iOS 17)
    if (browser_tombstone(sid, NO)) [browser_deleting removeObject:sid];
  }
}

// `sid` being deleted from the device (a drop): so marked here and across runs, its deletion begun at once where no
// browser keeping it is open (else as the last of them closes).
static void browser_store_drop_id(NSString *sid) {
  if (!browser_deleting) browser_deleting = [NSMutableSet new];
  if (!browser_drops_of) browser_drops_of = [NSMutableDictionary new];
  [browser_deleting addObject:sid];
  browser_drops_of[sid] = @(browser_drops_of[sid].unsignedIntegerValue + 1);
  if (!browser_tombstone(sid, YES))
    vlog(@"views: a browser partition's tombstone not written: its deletion kept for this run alone");
  if (!browser_kept_open_id(sid, nil)) browser_store_delete_id(sid);
}

// The deletions a run before this one did not finish (its tombstones) taken up again, once a run.
static BOOL browser_swept;
static void browser_sweep(void) {
  if (browser_swept) return;
  browser_swept = YES;
  if (!browser_deleting) browser_deleting = [NSMutableSet new];
  for (NSString *sid in browser_tombstones())
    if (![browser_deleting containsObject:sid] && [[NSUUID alloc] initWithUUIDString:sid]) {
      [browser_deleting addObject:sid];
      browser_store_delete_id(sid);
    }
}

// Whether `partition`'s store on the device is being deleted (this run, or a run before's left so: its tombstones read
// once, as the run's first browser opens or partition drops, browser_sweep).
static BOOL browser_being_deleted(NSString *partition) {
  browser_sweep();
  return [browser_deleting containsObject:browser_store_id(partition).UUIDString];
}

// Whether `p` may name a partition: no control character in it (ui's browser_partition_ok).
static BOOL browser_partition_ok(NSString *p) {
  for (NSUInteger i = 0; i < p.length; i++) {
    unichar c = [p characterAtIndex:i];
    if (c < 0x20 || c == 0x7f) return NO;
  }
  return YES;
}

static NSMutableDictionary<NSString *, NSNumber *> *browser_drop_gens;

static NSUInteger browser_drop_gen_of(NSString *partition) {
  return browser_drop_gens[partition ?: @""].unsignedIntegerValue;
}

void mb_host_browser_drop_partition(moonbit_string_t s) {
  NSString *partition = mb_ns_from_string(s) ?: @"";
  // (one no browser may have: none of its data is anywhere)
  if (!browser_partition_ok(partition)) return;
  if (!browser_drop_gens) browser_drop_gens = [NSMutableDictionary new];
  browser_drop_gens[partition] = @(browser_drop_gens[partition].unsignedIntegerValue + 1);
  for (NSNumber *keep in @[ @NO, @YES ]) {
    NSString *key = browser_store_key(partition, keep.boolValue);
    WKWebsiteDataStore *store = browser_stores[key];
    [browser_stores removeObjectForKey:key];
    // (what its browsers still open hold cleared too: their cookies, storage and cache; the views themselves the app's)
    if (store)
      [store removeDataOfTypes:[WKWebsiteDataStore allWebsiteDataTypes]
                 modifiedSince:[NSDate distantPast]
             completionHandler:^{
             }];
  }
  // (its store on the device, a run's before this one's too: being deleted from now till it is, at once where no
  // browser of it is open, else as the last of them closes; a browser of it open keeps the store it has, its data
  // cleared; one opened meanwhile has the run's store of it, never that one)
  if (partition.length) {
    browser_sweep();
    [browser_stores removeObjectForKey:browser_store_key(partition, YES)];
    browser_store_drop_id(browser_store_id(partition).UUIDString);
  }
  vlog(@"views: browser partition dropped (%lu characters)", (unsigned long)partition.length);
}
