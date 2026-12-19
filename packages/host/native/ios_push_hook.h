// Background push prefetch hooks an embedding app's core may implement (iOS host).
// Kept free of UIKit imports so host unit tests can link the weak default directly.
#ifndef MB_IOS_PUSH_HOOK_H
#define MB_IOS_PUSH_HOOK_H

#import <Foundation/Foundation.h>

// `away`: ms since backgrounding or the previous push wake, -1 when never foregrounded. `finish` runs once on main.
void mb_core_pushed(NSString *workspace, NSString *station, NSString *session, NSString *seq, double away,
                    void (^finish)(BOOL brought));

// Extended background push prefetch hook accepting the full remote notification dictionary.
// Weak default forwards the original fields to `mb_core_pushed` so existing embedding apps need no change.
__attribute__((weak)) void mb_core_pushed_info(NSDictionary *info, double away, void (^finish)(BOOL brought)) {
  NSString *(^text)(NSString *) = ^NSString *(NSString *key) {
    return [info[key] isKindOfClass:NSString.class] ? info[key] : nil;
  };
  mb_core_pushed(text(@"workspace"), text(@"station"), text(@"session"), text(@"seq"), away, finish);
}

#endif
