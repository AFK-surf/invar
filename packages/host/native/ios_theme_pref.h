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

#endif
