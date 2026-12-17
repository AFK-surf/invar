// What the app is and where it keeps its data, on macOS and iOS alike (mac_app.m and ios_app.m each include it once):
// @hostapi.data_root, preferred_languages, web_view_available, app_version_string. Strings are handed on malloc'd,
// UTF-8 (host_native.pion frees them); NULL is "".
#ifndef MB_APPLE_APP_INFO_H
#define MB_APPLE_APP_INFO_H

#import <Foundation/Foundation.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "locale_parse.h"

static char *mb_apple_dup_utf8(NSString *s) {
  const char *u = s.length ? s.UTF8String : "";
  return strdup(u ? u : "");
}

// The app's data folder: its Application Support's, in a folder of the bundle's id (the process's name for a program
// with no bundle, as WebKit keeps such a program's stores apart: apple_views.m's browser partitions are kept in it, and
// mac_app.m's updater's state in its updater/ for a bundled app). Its path alone, found once and never made here (as
// apple_views.m's browser_tombstone_dir): whoever writes in it makes it, on a thread of its own. nil where there is
// none (no Application Support, a name that is no folder's).
static NSString *mb_apple_data_root(void) {
  static NSString *root;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    @autoreleasepool {
      NSString *base =
          NSSearchPathForDirectoriesInDomains(NSApplicationSupportDirectory, NSUserDomainMask, YES).firstObject;
      NSString *app = NSBundle.mainBundle.bundleIdentifier.length ? NSBundle.mainBundle.bundleIdentifier
                                                                  : NSProcessInfo.processInfo.processName;
      if (base.length && app.length && ![app containsString:@"/"] && ![app hasPrefix:@"."])
        root = [[base stringByAppendingPathComponent:app] copy];
    }
  });
  return root;
}

char *mb_host_data_root(void) {
  @autoreleasepool {
    return mb_apple_dup_utf8(mb_apple_data_root());
  }
}

static NSString *mb_collation_string(const char *bytes, int64_t len) {
  return len ? [[NSString alloc] initWithBytes:bytes length:(NSUInteger)len encoding:NSUTF8StringEncoding] : @"";
}

int32_t mb_host_locale_compare(const char *a, int64_t al, const char *b, int64_t bl,
                               const char *locale, int64_t len) {
  @autoreleasepool {
    NSString *sa = mb_collation_string(a, al), *sb = mb_collation_string(b, bl);
    if (!sa || !sb) return mb_locale_bytes(a, al, b, bl);
    NSString *tag = mb_collation_string(locale, len);
    NSLocale *loc = tag.length ? [NSLocale localeWithLocaleIdentifier:tag] : nil;
    NSComparisonResult order = loc ? [sa compare:sb options:0 range:NSMakeRange(0, sa.length) locale:loc]
                                   : [sa localizedCompare:sb];
    return (order == NSOrderedDescending) - (order == NSOrderedAscending);
  }
}

// The person's languages, most preferred first (NSLocale's, as the system's settings have them, asked anew each time:
// they may be changed while the app runs), as BCP-47 tags one a line (locale_parse.h).
char *mb_host_preferred_languages(void) {
  char list[MB_LOCALE_LIST_MOST] = "";
  @autoreleasepool {
    for (NSString *tag in NSLocale.preferredLanguages) {
      const char *u = tag.UTF8String;
      if (u) mb_locale_list_add(list, sizeof list, u, strlen(u));
    }
  }
  return strdup(list);
}

// WKWebView is the system's own.
int32_t mb_host_web_view_available(void) { return 1; }

// The version people read (Info.plist's CFBundleShortVersionString), "" where the bundle says none.
char *mb_host_app_version_string(void) {
  @autoreleasepool {
    id v = [NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleShortVersionString"];
    return mb_apple_dup_utf8([v isKindOfClass:NSString.class] ? (NSString *)v : nil);
  }
}

#endif
