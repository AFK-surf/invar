// Shared macOS non-activating fullscreen overlay panel recipe.
// Used by both `packages/host/native/apple_backdrop_warp.h` (native compositor BackdropWarp)
// and `packages/host/native/mac_app.m` (framework overlay windows opened via `{"overlay": true}`).

#ifndef INVAR_APPLE_OVERLAY_PANEL_H
#define INVAR_APPLE_OVERLAY_PANEL_H

#import <AppKit/AppKit.h>

static inline NSRect mb_apple_overlay_screen_frame(NSWindow *coverWin) {
  NSScreen *screen = (coverWin ? coverWin.screen : nil) ?: [NSScreen mainScreen] ?: NSScreen.screens.firstObject;
  return screen ? screen.frame : NSMakeRect(0, 0, 1280, 800);
}

static inline void mb_apple_overlay_configure_panel(NSPanel *panel, BOOL hasBelow) {
  if (!panel) return;
  panel.opaque = NO;
  panel.backgroundColor = [NSColor clearColor];
  panel.hasShadow = NO;
  panel.ignoresMouseEvents = YES;
  panel.hidesOnDeactivate = NO;
  panel.releasedWhenClosed = NO;
  panel.animationBehavior = NSWindowAnimationBehaviorNone;
  if (hasBelow) {
    // Stay on the referenced window's Space instead of following across all Spaces.
    panel.collectionBehavior = NSWindowCollectionBehaviorFullScreenAuxiliary |
                               NSWindowCollectionBehaviorStationary |
                               NSWindowCollectionBehaviorIgnoresCycle;
  } else {
    panel.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
                               NSWindowCollectionBehaviorFullScreenAuxiliary |
                               NSWindowCollectionBehaviorStationary |
                               NSWindowCollectionBehaviorIgnoresCycle;
  }
}

static inline void mb_apple_overlay_order_panel(NSPanel *panel, NSRect frame, NSWindow *belowWin) {
  if (!panel) return;
  [panel setFrame:frame display:NO];
  if (belowWin) {
    panel.level = belowWin.level;
    [panel orderWindow:NSWindowBelow relativeTo:belowWin.windowNumber];
  } else {
    panel.level = NSPopUpMenuWindowLevel;
    [panel orderFrontRegardless];
  }
}

#endif
