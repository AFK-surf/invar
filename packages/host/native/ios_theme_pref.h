// Theme preference selection before the first frame on iOS (mirrors Android's ThemePrefs.java):
// reads `invar.theme_pref` first, falling back to legacy `mbui.theme_pref` when unset so upgrades
// and apps writing the legacy key preserve the user's light/dark choice on cold launch.
#ifndef INVAR_IOS_THEME_PREF_H
#define INVAR_IOS_THEME_PREF_H

#import <Foundation/Foundation.h>

static NSString *const MB_THEME_PREF_KEY = @"invar.theme_pref";
static NSString *const MB_THEME_PREF_LEGACY_KEY = @"mbui.theme_pref";

static inline NSString *mb_ios_theme_pref_pick(NSString *now, NSString *before) {
  NSString *v = now ?: before;
  return ([v isEqualToString:@"light"] || [v isEqualToString:@"dark"]) ? v : @"system";
}

// Effective host dark-mode state for safe-area ground and status-bar style:
// explicit_dark >= 0 reflects an explicit `hostapi::set_dark` override (0=light, 1=dark);
// explicit_dark < 0 follows saved theme preference ("dark"/"light") or live system style ("system").
static inline BOOL mb_ios_effective_dark(int explicit_dark, NSString *pref, BOOL system_dark) {
  if (explicit_dark >= 0) return explicit_dark != 0;
  if ([pref isEqualToString:@"dark"]) return YES;
  if ([pref isEqualToString:@"light"]) return NO;
  return system_dark;
}

#endif
