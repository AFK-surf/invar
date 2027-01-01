// Pure Foundation/CoreGraphics state helpers for ios_nav.h, kept UIKit-free so macOS unit tests can verify them.
#import <CommonCrypto/CommonDigest.h>
#import <CoreFoundation/CoreFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#include <math.h>
#include <stdint.h>

typedef struct {
  BOOL valid;
  uintptr_t winTag;
  CGRect bounds;
  double radii[4];
} MBCornerCache;

// Maximum number of tabs shown in the main tab bar (including the `More` overflow slot when present).
static const NSUInteger mb_ios_nav_max_tabs = 4;

// Number of regular place tabs to show directly in the main tab bar, enforcing `mb_ios_nav_max_tabs` (including the
// `More` overflow slot when any overflow exists: either `hasAppMore` or `placesCount > mb_ios_nav_max_tabs`).
// If `visibleRegularCap > 0` (UIKit reported an even tighter fit), that tighter cap wins.
static inline NSUInteger mb_ios_nav_visible_regular_count(NSUInteger placesCount, BOOL hasAppMore,
                                                          NSUInteger visibleRegularCap) {
  if (placesCount == 0) return 0;
  NSUInteger count = placesCount;
  BOOL needsMore = hasAppMore || placesCount > mb_ios_nav_max_tabs;
  NSUInteger maxRegular = needsMore ? (mb_ios_nav_max_tabs - 1) : mb_ios_nav_max_tabs;
  if (count > maxRegular) count = maxRegular;
  if (visibleRegularCap > 0 && visibleRegularCap < count) count = visibleRegularCap;
  return count;
}

// Whether a non-action, non-prominent nav item represents the app's overflow (`More`) slot: a place or settings item
// carrying a non-empty menu of overflow destinations.
static inline BOOL mb_ios_nav_is_more_item(NSDictionary *d) {
  if (![d isKindOfClass:NSDictionary.class]) return NO;
  NSString *ident = [d[@"id"] isKindOfClass:NSString.class] ? d[@"id"] : nil;
  if (!ident.length) return NO;
  if (!([ident hasPrefix:@"place/"] || [ident isEqualToString:@"settings"])) return NO;
  NSArray *menu = [d[@"menu"] isKindOfClass:NSArray.class] ? d[@"menu"] : nil;
  return menu.count > 0;
}

typedef enum {
  MBIosNavItemKindPlace = 0,
  MBIosNavItemKindBarButton = 1,   // `act/` or `lead/` bar button item (may itself be prominent)
  MBIosNavItemKindActionTab = 2,   // prominent non-bar-button item routed to the dedicated prominent tab
  MBIosNavItemKindMore = 3,        // place/settings item carrying an overflow menu
} MBIosNavItemKind;

// Classify an item from a non-foldable nav group. Bar buttons (`act/` and `lead/`) take precedence over
// `prominent` so an active prominent bar button stays a UIBarButtonItem instead of replacing the tab bar's
// dedicated prominent action tab.
static inline MBIosNavItemKind mb_ios_nav_classify_item(NSDictionary *d, BOOL hasMore) {
  if (![d isKindOfClass:NSDictionary.class]) return MBIosNavItemKindPlace;
  NSString *ident = [d[@"id"] isKindOfClass:NSString.class] ? d[@"id"] : nil;
  if ([ident hasPrefix:@"act/"] || [ident hasPrefix:@"lead/"]) return MBIosNavItemKindBarButton;
  if ([d[@"prominent"] boolValue]) return MBIosNavItemKindActionTab;
  if (!hasMore && mb_ios_nav_is_more_item(d)) return MBIosNavItemKindMore;
  return MBIosNavItemKindPlace;
}

// Whether the resolved `wantId` matches a real selectable destination tab (excluding the dedicated
// prominent action tab). When false, the active destination is outside the tab bar and `tabBar.tintColor`
// should dim to `ink` while `view.tintColor` stays `accent` for prominent bar buttons.
static inline BOOL mb_ios_nav_tab_bar_uses_accent(NSString *wantId, NSString *actionId) {
  if (!wantId.length) return NO;
  if (actionId.length && [wantId isEqualToString:actionId]) return NO;
  return YES;
}

// Whether overflow handoff should anchor the morph glyph at the live pressed lens. True only when the
// live snapshot actually captured accented artwork inside the overflow slot; otherwise `overflowGlyphImage:`
// falls back to slot-centered `drawSlot:` and `handoffGlyphAtLens` must stay NO so both paths agree.
static inline BOOL mb_ios_nav_use_live_overflow_glyph(NSUInteger matchedAccentCount, CGFloat lensWidth) {
  return matchedAccentCount > 0 && lensWidth > 1;
}

// Clear the cached overflow layout signature if tabs changed while the tab bar was hidden (`bare`), so exiting `bare`
// still re-probes overflow with the new tab list.
static inline NSString *mb_ios_nav_next_overflow_layout_key(BOOL bare, BOOL tabsChanged, NSString *overflowLayoutKey) {
  if (bare && tabsChanged) return nil;
  return overflowLayoutKey;
}

// Re-probe UIKit tab overflow only when tabs are visible, attached to a window, uncollapsed, have more than one place,
// and either the tabs or the layout signature changed (never on a plain `bare: YES -> NO` reveal with unchanged layout).
static inline BOOL mb_ios_nav_needs_overflow_probe(BOOL bare, BOOL hasWindow, NSUInteger visibleRegularCap,
                                                   NSUInteger placesCount, BOOL tabsChanged, NSString *lkey,
                                                   NSString *overflowLayoutKey) {
  return !bare && hasWindow && visibleRegularCap == 0 && placesCount > 1 &&
         (tabsChanged || ![lkey isEqualToString:overflowLayoutKey]);
}

typedef enum {
  MBIosNavOverflowActionNoOverflowCache = 0, // All places fit (or tabBar has no overflow); cache lkey.
  MBIosNavOverflowActionNotLaidOut = 1,      // Regular tab frames are not laid out yet; clear cached lkey.
  MBIosNavOverflowActionCollapse = 2,        // Genuine overflow: 0 < visiblePlaces < allPlacesCount.
} MBIosNavOverflowAction;

// Decide overflow outcome after measuring regular place tab frames. On iOS 27.1+ with a prominent action tab,
// `tabBarItemCount < tabsCount` holds even when every regular place fits (`visiblePlaces >= allPlacesCount`);
// caching `lkey` prevents repeated synchronous `layoutIfNeeded` overflow probes on every `nav_bar` spec change.
static inline MBIosNavOverflowAction mb_ios_nav_overflow_action(NSUInteger tabBarItemCount, NSUInteger tabsCount,
                                                                NSUInteger visiblePlaces, NSUInteger allPlacesCount) {
  if (tabBarItemCount == 0 || tabBarItemCount >= tabsCount) return MBIosNavOverflowActionNoOverflowCache;
  if (allPlacesCount == 0 || visiblePlaces >= allPlacesCount) return MBIosNavOverflowActionNoOverflowCache;
  if (visiblePlaces == 0) return MBIosNavOverflowActionNotLaidOut;
  return MBIosNavOverflowActionCollapse;
}

// Whether `checkOverflowAfterLayout` should inspect per-tab frames when uncollapsed. Skips once `overflowLayoutKey`
// already matches `lkey` unless `provisional` is set (allowing one post-layout confirmation pass after `tabsChanged`
// in case UIKit deferred prominent-bar layout past the synchronous `layoutIfNeeded`).
static inline BOOL mb_ios_nav_should_check_overflow_after_layout(NSUInteger visibleRegularCap, NSString *lkey,
                                                                 NSString *overflowLayoutKey, BOOL provisional,
                                                                 NSUInteger tabBarItemCount, NSUInteger tabsCount) {
  if (visibleRegularCap > 0) return NO;
  if (!provisional && lkey.length && [lkey isEqualToString:overflowLayoutKey]) return NO;
  return tabBarItemCount > 0 && tabBarItemCount < tabsCount;
}

// Deterministic length-prefixed key for displayed tab structure (regular places, overflow More tab, and action tab).
// Intentionally omits accent color (`chosen_ink`) so accent/theme changes update tint/wash in place without tearing
// down and rebuilding `UITabBarController.tabs`.
static inline NSString *mb_ios_nav_tabs_key(NSArray<NSDictionary *> *visible, BOOL hasOverflow, NSString *moreId,
                                            NSDictionary *act) {
  NSMutableString *key = [NSMutableString string];
  for (id row in visible) {
    if (![row isKindOfClass:NSDictionary.class]) continue;
    NSDictionary *t = (NSDictionary *)row;
    NSString *ident = [t[@"id"] isKindOfClass:NSString.class] ? t[@"id"] : @"";
    [key appendFormat:@"%lu:%@|", (unsigned long)ident.length, ident];
  }
  if (hasOverflow) {
    NSString *mid = moreId ?: @"";
    [key appendFormat:@"M%lu:%@|", (unsigned long)mid.length, mid];
  }
  if ([act isKindOfClass:NSDictionary.class]) {
    NSString *aid = [act[@"id"] isKindOfClass:NSString.class] ? act[@"id"] : @"";
    NSString *atitle = [act[@"title"] isKindOfClass:NSString.class] ? act[@"title"] : @"";
    NSString *aicon = [act[@"icon"] isKindOfClass:NSString.class] ? act[@"icon"] : @"";
    [key appendFormat:@"!%lu:%@|%lu:%@|%lu:%@", (unsigned long)aid.length, aid,
         (unsigned long)atitle.length, atitle, (unsigned long)aicon.length, aicon];
  }
  return key;
}

// Whether `apply:` should synchronously invoke `washAction` to attach, hide, or re-tint the prominent tab's glass wash.
static inline BOOL mb_ios_nav_wash_needed(BOOL tabsChanged, BOOL hiddenChanged, BOOL bare, BOOL hasActionInk,
                                          BOOL washInWindow, BOOL washInkMatches) {
  BOOL skipSyncWash = hiddenChanged && !bare && !tabsChanged;
  if (skipSyncWash) return NO;
  if (tabsChanged || hiddenChanged) return YES;
  return hasActionInk && !bare && (!washInWindow || !washInkMatches);
}

// Whether `apply:` should also schedule an async follow-up `washAction` on the next runloop turn (only needed when
// UIKit may still be creating or re-mounting the platter, not for an in-place re-tint of a mounted wash).
static inline BOOL mb_ios_nav_wash_async_needed(BOOL tabsChanged, BOOL hiddenChanged, BOOL bare, BOOL hasActionInk,
                                                BOOL washInWindow) {
  if (!hasActionInk || bare) return NO;
  return tabsChanged || hiddenChanged || !washInWindow;
}

// Whether the tabs' dots must be placed again: they were last placed for the dots `placed` with the bar up or away
// (`placedUp`), and now `said` are said and the bar is `up`. The same dots with the bar come up since are placed again:
// said while it was away, none could be.
static inline BOOL mb_ios_nav_dots_stale(NSSet<NSString *> *placed, BOOL placedUp, NSSet<NSString *> *said, BOOL up) {
  if (placedUp != up) return YES;
  return placed.count != said.count || (said.count && ![placed isEqualToSet:said]);
}

// What the overflow slot's picture shows of a place: its id, icon and title (never its dot or its menu, which are not
// drawn in it).
static inline BOOL mb_ios_nav_same_art_place(NSDictionary *a, NSDictionary *b) {
  if (a == b) return YES;
  if (!a || !b) return NO;
  for (NSString *k in @[ @"id", @"icon", @"title" ]) {
    id x = a[k], y = b[k];
    if (x != y && ![x isEqual:y]) return NO;
  }
  return YES;
}

// Whether the bars applied again leave the overflow slot's picture as it was drawn: the same place, in the menu or not,
// in the same ink, with nothing having let the picture go since (`artKey` nil). Which way the bar stands and its looks
// are not asked here: a layout or the selection that follows asks them.
static inline BOOL mb_ios_nav_more_art_kept(NSString *artKey, NSDictionary *drawn, BOOL drawnInMenu, uint64_t drawnInk,
                                            NSDictionary *place, BOOL inMenu, uint64_t ink) {
  return artKey.length > 0 && place && drawnInMenu == inMenu && drawnInk == ink && mb_ios_nav_same_art_place(drawn, place);
}

// Whether a tab slot needs its navigation bar items synchronized to the latest `actsKey`.
static inline BOOL mb_ios_nav_slot_needs_bar_items(NSString *appliedActsKey, NSString *actsKey, BOOL hasLastItems) {
  if (!hasLastItems || !actsKey.length) return NO;
  return ![appliedActsKey isEqualToString:actsKey];
}

// Cache key for rendered nav bar icon, badge, and letter images.
static inline NSString *mb_ios_nav_icon_cache_key(char kind, CGFloat size, CGFloat scale, NSString *spec) {
  return [NSString stringWithFormat:@"%c:%.2f:%.2f:%@", kind, (double)size, (double)scale, spec ?: @""];
}

// Cache key for composite avatar icons (`nav_avatars`). Hashes specs longer than 256 characters (e.g. inline
// base64 `data:` URLs) with SHA-256 so large URLs are not copied verbatim into NSCache keys on every lookup.
static inline NSString *mb_ios_nav_avatar_cache_key(CGFloat size, CGFloat scale, NSString *spec) {
  NSString *s = spec ?: @"";
  if (s.length <= 256) return mb_ios_nav_icon_cache_key('a', size, scale, s);
  NSData *utf8 = [s dataUsingEncoding:NSUTF8StringEncoding];
  unsigned char digest[CC_SHA256_DIGEST_LENGTH];
  CC_SHA256(utf8.bytes, (CC_LONG)utf8.length, digest);
  static const char hex[] = "0123456789abcdef";
  char out[CC_SHA256_DIGEST_LENGTH * 2 + 1];
  for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) {
    out[i * 2] = hex[(digest[i] >> 4) & 0xF];
    out[i * 2 + 1] = hex[digest[i] & 0xF];
  }
  out[CC_SHA256_DIGEST_LENGTH * 2] = '\0';
  return [NSString stringWithFormat:@"a#:%.2f:%.2f:%lu:%s", (double)size, (double)scale, (unsigned long)utf8.length, out];
}

// Compact deterministic key for a floating glass button spec + ink RGBA value, avoiding multi-line NSDictionary
// description allocations on every nav_bar apply. Every string field is length-prefixed so arbitrary user text
// (such as workspace titles containing control characters) cannot collide across field boundaries.
static inline NSString *mb_ios_nav_floating_item_key(NSDictionary *d, uint64_t inkVal) {
  if (![d isKindOfClass:NSDictionary.class]) {
    return [NSString stringWithFormat:@"%llx", (unsigned long long)inkVal];
  }
  NSString *ident = [d[@"id"] isKindOfClass:NSString.class] ? d[@"id"] : @"";
  NSString *title = [d[@"title"] isKindOfClass:NSString.class] ? d[@"title"] : @"";
  NSString *icon = [d[@"icon"] isKindOfClass:NSString.class] ? d[@"icon"] : @"";
  int dot = [d[@"dot"] boolValue] ? 1 : 0;
  int prominent = [d[@"prominent"] boolValue] ? 1 : 0;
  NSMutableString *key = [NSMutableString stringWithFormat:@"%lu:%@|%lu:%@|%lu:%@|%d|%d|%llx",
                          (unsigned long)ident.length, ident, (unsigned long)title.length, title,
                          (unsigned long)icon.length, icon, dot, prominent, (unsigned long long)inkVal];
  NSArray *menu = [d[@"menu"] isKindOfClass:NSArray.class] ? d[@"menu"] : nil;
  for (id row in menu) {
    if (![row isKindOfClass:NSDictionary.class]) continue;
    NSDictionary *m = (NSDictionary *)row;
    NSString *mid = [m[@"id"] isKindOfClass:NSString.class] ? m[@"id"] : @"";
    NSString *mtitle = [m[@"title"] isKindOfClass:NSString.class] ? m[@"title"] : @"";
    int mchecked = [m[@"checked"] boolValue] ? 1 : 0;
    NSString *micon = [m[@"icon"] isKindOfClass:NSString.class] ? m[@"icon"] : @"";
    [key appendFormat:@";%lu:%@|%lu:%@|%d|%lu:%@",
         (unsigned long)mid.length, mid, (unsigned long)mtitle.length, mtitle, mchecked,
         (unsigned long)micon.length, micon];
  }
  return key;
}

// Whether a tint/ink color value needs to be applied to UIKit (always true before initialization, then only on change).
static inline BOOL mb_ios_nav_color_changed(BOOL initialized, uint64_t prevVal, uint64_t nextVal) {
  return !initialized || prevVal != nextVal;
}

// Whether a tab slot's UINavigationBar should be hidden. Non-empty bars are always shown;
// on vertical-bar hosts (iOS 27.1+), empty bars stay shown unless `bare && hasTitle` so the
// side column clears stale items; on standard iPhones, empty bars hide immediately so they do
// not reserve top navigation bar safe area.
static inline BOOL mb_ios_nav_bar_hidden(BOOL isVerticalBar, BOOL bare, NSUInteger itemCount, BOOL hasTitle) {
  if (itemCount > 0) return NO;
  if (isVerticalBar) return bare && hasTitle;
  return YES;
}

// Whether the prominent action tab's glass wash is enabled. Defaults to YES unless the JSON field
// is explicitly boolean `false` (`kCFBooleanFalse`), safely ignoring `nil`, `NSNull`, numbers, strings,
// arrays, or dictionaries without throwing unrecognized-selector exceptions.
static inline BOOL mb_ios_nav_action_wash_enabled(id value) {
  return value != (id)kCFBooleanFalse;
}

// Whether the prominent action tab's glyph image or glass wash needs refreshing in place without rebuilding tabs.
static inline BOOL mb_ios_nav_action_style_changed(BOOL initialized, BOOL prevWash, BOOL nextWash,
                                                   uint64_t prevVal, uint64_t nextVal) {
  return !initialized || prevWash != nextWash || prevVal != nextVal;
}

// Single source of truth for matching a tab bar platter rect against `[UITab frameInView:]` in root coordinates
// (midpoint and width within 2pt, rejecting empty/Null/Infinite rects). Used by both `nav_platter` and the O(1)
// `washAction` fast path so a mounted platter that has not moved always hits the fast path.
static inline BOOL mb_ios_nav_wash_rect_matches(CGRect washInRoot, CGRect tabInRoot) {
  if (CGRectIsNull(washInRoot) || CGRectIsInfinite(washInRoot) || CGRectIsEmpty(washInRoot)) return NO;
  if (CGRectIsNull(tabInRoot) || CGRectIsInfinite(tabInRoot) || CGRectIsEmpty(tabInRoot)) return NO;
  return fabs(CGRectGetMidX(washInRoot) - CGRectGetMidX(tabInRoot)) < 2.0 &&
         fabs(CGRectGetMidY(washInRoot) - CGRectGetMidY(tabInRoot)) < 2.0 &&
         fabs(washInRoot.size.width - tabInRoot.size.width) < 2.0;
}

static inline BOOL mb_corner_cache_hit(const MBCornerCache *cache, uintptr_t winTag, CGRect bounds, int corner,
                                       double *outRadius) {
  if (!cache || !cache->valid || winTag == 0 || cache->winTag != winTag) return NO;
  if (!CGRectEqualToRect(cache->bounds, bounds)) return NO;
  if (outRadius) *outRadius = cache->radii[corner & 3];
  return YES;
}

static inline void mb_corner_cache_store(MBCornerCache *cache, uintptr_t winTag, CGRect bounds, const double radii[4]) {
  if (!cache) return;
  cache->valid = (winTag != 0);
  cache->winTag = winTag;
  cache->bounds = bounds;
  for (int i = 0; i < 4; i++) cache->radii[i] = radii[i];
}

static inline void mb_corner_cache_invalidate(MBCornerCache *cache) {
  if (!cache) return;
  cache->valid = NO;
  cache->winTag = 0;
  cache->bounds = CGRectZero;
}
