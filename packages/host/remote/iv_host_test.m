#import <AppKit/AppKit.h>
#include <assert.h>
#include <mach/mach.h>
#include <objc/runtime.h>
#include "iv_mac.h"

static int64_t graphics(void) {
  task_vm_info_data_t info = {0};
  mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
  assert(task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count) == KERN_SUCCESS);
  assert(count >= TASK_VM_INFO_REV3_COUNT);
  return info.ledger_tag_graphics_footprint;
}

static int edits, focus;
static int hit(void *ctx, double x, double y) { return x < 45; }
static void focused(void *ctx, int value) { focus = value; }
static void text(void *ctx, int kind, const char *p, size_t n, int start, int count) {
  assert(n == 3 && !memcmp(p, "字", 3));
  assert(kind == (edits == 0 ? 1 : 0));
  ++edits;
}
static void *children(void *ctx) { return ctx; }

static int moves, exits, drags, ups, enters;
// Per-view tallies for the dual hit-rect views, told apart by their input context.
static void *ctxA, *ctxB;
static int movesA, movesB, exitsA, exitsB;
static void view_counts_reset(void) { movesA = movesB = exitsA = exitsB = 0; }
static int pointer_event(void *ctx, void *native, double x, double y) {
  NSEvent *e = (__bridge NSEvent *)native;
  if (ctx && ctx == ctxA) {
    movesA += e.type == NSEventTypeMouseMoved;
    exitsA += e.type == NSEventTypeMouseExited;
  } else if (ctx && ctx == ctxB) {
    movesB += e.type == NSEventTypeMouseMoved;
    exitsB += e.type == NSEventTypeMouseExited;
  }
  moves += e.type == NSEventTypeMouseMoved;
  enters += e.type == NSEventTypeMouseEntered;
  exits += e.type == NSEventTypeMouseExited;
  drags += e.type == NSEventTypeLeftMouseDragged;
  ups += e.type == NSEventTypeLeftMouseUp;
  return 1;
}

static NSEvent *mouse_event(NSEventType type, int x) {
  return [NSEvent mouseEventWithType:type location:NSMakePoint(x, 25) modifierFlags:0 timestamp:0
                       windowNumber:0 context:nil eventNumber:0 clickCount:0 pressure:0];
}

// Swizzled NSEvent monitor class methods: capture the local monitor handler iv_mac.m registers (still passing
// through to AppKit) and count its removal.
static Method add_local_method, remove_method;
static IMP add_local_original, remove_original;
static NSEvent *(^spy_local_handler)(NSEvent *);
static id spy_local_token;
static NSEventMask spy_local_mask;
static int local_adds, local_removes;
static id spy_add_local(id self, SEL cmd, NSEventMask mask, NSEvent *(^handler)(NSEvent *)) {
  id token = ((id (*)(id, SEL, NSEventMask, NSEvent *(^)(NSEvent *)))add_local_original)(self, cmd, mask, handler);
  ++local_adds;
  spy_local_mask = mask;
  spy_local_handler = handler;
  spy_local_token = token;
  return token;
}
static void spy_remove(id self, SEL cmd, id monitor) {
  if (monitor && monitor == spy_local_token) ++local_removes;
  ((void (*)(id, SEL, id))remove_original)(self, cmd, monitor);
}
static void hit_spy_install(void) {
  local_adds = local_removes = 0;
  spy_local_mask = 0;
  add_local_method = class_getClassMethod([NSEvent class], @selector(addLocalMonitorForEventsMatchingMask:handler:));
  remove_method = class_getClassMethod([NSEvent class], @selector(removeMonitor:));
  assert(add_local_method && remove_method);
  add_local_original = method_setImplementation(add_local_method, (IMP)spy_add_local);
  remove_original = method_setImplementation(remove_method, (IMP)spy_remove);
}
static void hit_spy_restore_add(void) { method_setImplementation(add_local_method, add_local_original); }
static void hit_spy_restore_remove(void) {
  method_setImplementation(remove_method, remove_original);
  spy_local_handler = nil;
  spy_local_token = nil;
}
// A window whose occlusion the test sets, so passive forwarding runs the same on locked and headless machines.
@interface IVTestWindow : NSWindow
@property BOOL fakeOcclusion, testVisible, sawIgnoresMouseYes;
@end
@implementation IVTestWindow
- (NSWindowOcclusionState)occlusionState {
  return !self.fakeOcclusion ? [super occlusionState] : self.testVisible ? NSWindowOcclusionStateVisible : 0;
}
- (void)setIgnoresMouseEvents:(BOOL)flag {
  if (flag) self.sawIgnoresMouseYes = YES;
  [super setIgnoresMouseEvents:flag];
}
@end
// Runs the captured local monitor on a pointer event at window point (x, 40).
static NSEvent *monitor(NSEventType type, double x, NSTimeInterval ts, NSInteger win) {
  NSEvent *e = [NSEvent mouseEventWithType:type location:NSMakePoint(x, 40) modifierFlags:0 timestamp:ts
      windowNumber:win context:nil eventNumber:0 clickCount:0 pressure:0];
  assert((spy_local_mask & NSEventMaskFromType(type)) != 0);
  assert(spy_local_handler && spy_local_handler(e) == e);
  return e;
}

static void test_hover(NSView *v) {
  [v updateTrackingAreas];
  NSTrackingAreaOptions expected = NSTrackingMouseMoved | NSTrackingMouseEnteredAndExited |
                                    NSTrackingActiveAlways | NSTrackingInVisibleRect;
  assert(v.trackingAreas.count == 1 && (v.trackingAreas.firstObject.options & expected) == expected);
  void *view = (__bridge void *)v;
  NSEvent *inside = mouse_event(NSEventTypeMouseMoved, 20), *outside = mouse_event(NSEventTypeMouseMoved, 70);
  iv_mac_flags(view, MB_EMBED_CLICK_THROUGH);
  [v mouseMoved:inside];
  iv_mac_flags(view, 0);
  [v mouseMoved:outside];
  assert(!moves && !exits);
  [v mouseEntered:[NSEvent enterExitEventWithType:NSEventTypeMouseEntered location:inside.locationInWindow
      modifierFlags:0 timestamp:0 windowNumber:0 context:nil eventNumber:0 trackingNumber:0 userData:NULL]];
  [v mouseMoved:inside];
  assert(enters == 1 && moves == 1);
  [v mouseMoved:outside];
  [v mouseMoved:outside];
  assert(exits == 1 && moves == 1);
  [v mouseMoved:inside];
  NSView *cover = [[NSView alloc] initWithFrame:v.frame];
  [v.superview addSubview:cover];
  [v mouseMoved:inside];
  assert(exits == 2 && moves == 2);
  [cover removeFromSuperview];
  [v mouseDown:mouse_event(NSEventTypeLeftMouseDown, 20)];
  [v mouseDragged:mouse_event(NSEventTypeLeftMouseDragged, 70)];
  [v mouseExited:[NSEvent enterExitEventWithType:NSEventTypeMouseExited location:outside.locationInWindow
      modifierFlags:0 timestamp:0 windowNumber:0 context:nil eventNumber:0 trackingNumber:0 userData:NULL]];
  assert(drags == 1 && exits == 2);
  [v mouseUp:mouse_event(NSEventTypeLeftMouseUp, 70)];
  assert(ups == 1 && exits == 3);
  [v mouseMoved:inside];
  iv_mac_flags(view, MB_EMBED_CLICK_THROUGH);
  assert(moves == 3 && exits == 4);
  iv_mac_flags(view, 0);
  puts("hover: inactive tracking, first responder, hit policy, sibling and drag release ok");
}

static IVTestWindow *make_overlay_window(NSWindowStyleMask styleMask, BOOL opaque) {
  IVTestWindow *win = [[IVTestWindow alloc] initWithContentRect:NSMakeRect(0, 0, 100, 80)
                                                      styleMask:styleMask
                                                        backing:NSBackingStoreBuffered
                                                          defer:NO];
  win.releasedWhenClosed = NO;
  win.opaque = opaque;
  win.contentView = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 100, 80)];
  win.ignoresMouseEvents = NO;
  return win;
}

static void test_window_click_through_flag(const iv_mac_input *input) {
  double farRect[4] = {-100000.0, -100000.0, 1.0, 1.0};
  double allRect[4] = {-1000000.0, -1000000.0, 2000000.0, 2000000.0};

  // A) Without MB_EMBED_WINDOW_CLICK_THROUGH, any non-IVInputView sibling keeps ignoresMouseEvents == NO.
  IVTestWindow *win = make_overlay_window(NSWindowStyleMaskBorderless, NO);
  NSView *content = win.contentView;
  NSVisualEffectView *vev = [[NSVisualEffectView alloc] initWithFrame:content.bounds];
  [content addSubview:vev];
  void *view = NULL;
  assert(iv_mac_attach((__bridge void *)content, input, 0, &view) == IV_OK);
  NSView *iv = (__bridge NSView *)view;
  iv_mac_set_hit_rects(view, farRect, 1);
  assert(win.ignoresMouseEvents == NO);

  // Also verify NSButton, NSMenu-bearing view, and NSViewController view stay clickable without the flag.
  [vev removeFromSuperview];
  NSButton *btn = [[NSButton alloc] initWithFrame:NSMakeRect(0, 0, 20, 20)];
  btn.menu = [[NSMenu alloc] initWithTitle:@"ctx"];
  [content addSubview:btn];
  iv_mac_set_hit_rects(view, farRect, 1);
  assert(win.ignoresMouseEvents == NO);
  [btn removeFromSuperview];

  NSViewController *vc = [[NSViewController alloc] init];
  vc.view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 20, 20)];
  [content addSubview:vc.view];
  iv_mac_set_hit_rects(view, farRect, 1);
  assert(win.ignoresMouseEvents == NO);
  [vc.view removeFromSuperview];

  // B) Dynamic iv_mac_flags toggle with NSVisualEffectView sibling: opt-in toggles, clear restores.
  [content addSubview:vev];
  iv_mac_flags(view, MB_EMBED_WINDOW_CLICK_THROUGH);
  assert(win.ignoresMouseEvents == YES);
  iv_mac_set_hit_rects(view, allRect, 1);
  assert(win.ignoresMouseEvents == NO);
  iv_mac_set_hit_rects(view, farRect, 1);
  assert(win.ignoresMouseEvents == YES);
  iv_mac_flags(view, 0);
  assert(win.ignoresMouseEvents == NO);
  iv_mac_flags(view, MB_EMBED_WINDOW_CLICK_THROUGH);
  assert(win.ignoresMouseEvents == YES);
  iv.hidden = YES;
  assert(win.ignoresMouseEvents == NO);
  iv.hidden = NO;
  assert(win.ignoresMouseEvents == YES);
  iv_mac_set_hit_rects(view, NULL, 0);
  assert(win.ignoresMouseEvents == NO);
  iv_mac_set_hit_rects(view, farRect, 1);
  assert(win.ignoresMouseEvents == YES);
  iv_mac_detach(view);
  assert(win.ignoresMouseEvents == NO);

  // Initial ignoresMouseEvents == YES restores to YES when flag/hit_rects clear or view detaches.
  win.ignoresMouseEvents = YES;
  void *initYes = NULL;
  assert(iv_mac_attach((__bridge void *)content, input, MB_EMBED_WINDOW_CLICK_THROUGH, &initYes) == IV_OK);
  iv_mac_set_hit_rects(initYes, allRect, 1);
  assert(win.ignoresMouseEvents == NO);
  iv_mac_flags(initYes, 0);
  assert(win.ignoresMouseEvents == YES);
  iv_mac_flags(initYes, MB_EMBED_WINDOW_CLICK_THROUGH);
  assert(win.ignoresMouseEvents == NO);
  iv_mac_detach(initYes);
  assert(win.ignoresMouseEvents == YES);
  win.ignoresMouseEvents = NO;

  // C) Sibling non-hit-rect IVInputView still keeps the window clickable even with the flag.
  void *owned = NULL, *sib = NULL;
  assert(iv_mac_attach((__bridge void *)vev, input, MB_EMBED_WINDOW_CLICK_THROUGH, &owned) == IV_OK);
  assert(iv_mac_attach((__bridge void *)content, input, 0, &sib) == IV_OK);
  iv_mac_set_hit_rects(owned, farRect, 1);
  assert(win.ignoresMouseEvents == NO);
  iv_mac_detach(sib);
  assert(win.ignoresMouseEvents == YES);
  iv_mac_detach(owned);
  assert(win.ignoresMouseEvents == NO);

  // D) Dual IVInputView where the second sits inside a plain NSView wrapper: attaching the clickable
  //    sibling must never transiently flip ignoresMouseEvents to YES, and detaching restores cleanly.
  IVTestWindow *dualWin = make_overlay_window(NSWindowStyleMaskBorderless, NO);
  NSView *secondWrap = [[NSView alloc] initWithFrame:dualWin.contentView.bounds];
  [dualWin.contentView addSubview:secondWrap];
  void *firstIv = NULL, *secondIv = NULL;
  assert(iv_mac_attach((__bridge void *)dualWin.contentView, input, 0, &firstIv) == IV_OK);
  iv_mac_set_hit_rects(firstIv, farRect, 1);
  assert(dualWin.ignoresMouseEvents == NO);
  dualWin.sawIgnoresMouseYes = NO;
  assert(iv_mac_attach((__bridge void *)secondWrap, input, 0, &secondIv) == IV_OK);
  assert(!dualWin.sawIgnoresMouseYes && dualWin.ignoresMouseEvents == NO);
  iv_mac_detach(secondIv);
  assert(dualWin.ignoresMouseEvents == NO);
  [secondWrap removeFromSuperview];
  iv_mac_set_hit_rects(firstIv, farRect, 1);
  assert(dualWin.ignoresMouseEvents == YES);
  iv_mac_detach(firstIv);
  assert(dualWin.ignoresMouseEvents == NO);
  [dualWin close];

  // D2) Off-window prebuilt subtrees mounted via w.contentView = root or addSubview:subRoot must never
  //     transiently flip ignoresMouseEvents to YES while AppKit walks viewDidMoveToWindow recursively.
  for (int mode = 0; mode < 3; ++mode) {
    IVTestWindow *preWin = make_overlay_window(NSWindowStyleMaskBorderless, NO);
    NSView *root = [[NSView alloc] initWithFrame:preWin.contentView.bounds];
    if (mode == 2) {
      [root addSubview:[[NSVisualEffectView alloc] initWithFrame:root.bounds]];
    }
    void *preA = NULL, *preB = NULL;
    int aFlags = (mode == 2) ? MB_EMBED_WINDOW_CLICK_THROUGH : 0;
    assert(iv_mac_attach((__bridge void *)root, input, aFlags, &preA) == IV_OK);
    iv_mac_set_hit_rects(preA, farRect, 1);
    assert(iv_mac_attach((__bridge void *)root, input, 0, &preB) == IV_OK);
    preWin.sawIgnoresMouseYes = NO;
    if (mode == 1) [preWin.contentView addSubview:root];
    else preWin.contentView = root;
    assert(!preWin.sawIgnoresMouseYes && preWin.ignoresMouseEvents == NO);
    // Once B detaches, A alone resumes hit-rect passthrough; replacing contentView restores NO immediately.
    iv_mac_detach(preB);
    assert(preWin.ignoresMouseEvents == YES);
    preWin.contentView = [[NSButton alloc] initWithFrame:preWin.contentView.bounds];
    assert(preWin.ignoresMouseEvents == NO);
    iv_mac_detach(preA);
    assert(preWin.ignoresMouseEvents == NO);
    [preWin close];
  }

  // D3) Direct cross-window move (src -> dst without removing first) across both sibling orders,
  //     pure/mixed overlays, and addSubview: vs contentView = must never flip either window to YES.
  for (int mixed = 0; mixed < 2; ++mixed) {
    for (int order = 0; order < 2; ++order) {
      for (int mountMode = 0; mountMode < 2; ++mountMode) {
        IVTestWindow *src = make_overlay_window(NSWindowStyleMaskBorderless, NO);
        IVTestWindow *dst = make_overlay_window(NSWindowStyleMaskBorderless, NO);
        NSView *root = [[NSView alloc] initWithFrame:src.contentView.bounds];
        if (mixed) [root addSubview:[[NSVisualEffectView alloc] initWithFrame:root.bounds]];
        void *a = NULL, *b = NULL;
        int aFlags = mixed ? MB_EMBED_WINDOW_CLICK_THROUGH : 0;
        if (order == 0) {
          assert(iv_mac_attach((__bridge void *)root, input, aFlags, &a) == IV_OK);
          assert(iv_mac_attach((__bridge void *)root, input, 0, &b) == IV_OK);
        } else {
          assert(iv_mac_attach((__bridge void *)root, input, 0, &b) == IV_OK);
          assert(iv_mac_attach((__bridge void *)root, input, aFlags, &a) == IV_OK);
        }
        iv_mac_set_hit_rects(a, farRect, 1);
        [src.contentView addSubview:root];
        assert(!src.sawIgnoresMouseYes && src.ignoresMouseEvents == NO);
        src.sawIgnoresMouseYes = NO;
        dst.sawIgnoresMouseYes = NO;
        if (mountMode == 0) [dst.contentView addSubview:root];
        else dst.contentView = root;
        assert(!src.sawIgnoresMouseYes && !dst.sawIgnoresMouseYes);
        assert(src.ignoresMouseEvents == NO && dst.ignoresMouseEvents == NO);
        iv_mac_detach(b);
        assert(dst.ignoresMouseEvents == YES);
        iv_mac_detach(a);
        assert(dst.ignoresMouseEvents == NO);
        [src close];
        [dst close];
      }
    }
  }

  // D4) Replacing contentView with a button or removing root while B is still attached (mixed B->A)
  //     must never transiently flip ignoresMouseEvents to YES.
  for (int op = 0; op < 2; ++op) {
    IVTestWindow *remWin = make_overlay_window(NSWindowStyleMaskBorderless, NO);
    NSView *root = [[NSView alloc] initWithFrame:remWin.contentView.bounds];
    [root addSubview:[[NSVisualEffectView alloc] initWithFrame:root.bounds]];
    void *a = NULL, *b = NULL;
    assert(iv_mac_attach((__bridge void *)root, input, 0, &b) == IV_OK);
    assert(iv_mac_attach((__bridge void *)root, input, MB_EMBED_WINDOW_CLICK_THROUGH, &a) == IV_OK);
    iv_mac_set_hit_rects(a, farRect, 1);
    [remWin.contentView addSubview:root];
    remWin.sawIgnoresMouseYes = NO;
    if (op == 0) remWin.contentView = [[NSButton alloc] initWithFrame:remWin.contentView.bounds];
    else [root removeFromSuperview];
    assert(!remWin.sawIgnoresMouseYes && remWin.ignoresMouseEvents == NO);
    iv_mac_detach(b);
    iv_mac_detach(a);
    assert(remWin.ignoresMouseEvents == NO);
    [remWin close];
  }

  // D5) Hiding/unhiding parent container (B->A hide, A->B show) in pure and mixed overlays must never
  //     transiently flip ignoresMouseEvents to YES.
  for (int mixed = 0; mixed < 2; ++mixed) {
    for (int order = 0; order < 2; ++order) {
      IVTestWindow *hidWin = make_overlay_window(NSWindowStyleMaskBorderless, NO);
      NSView *root = [[NSView alloc] initWithFrame:hidWin.contentView.bounds];
      if (mixed) [root addSubview:[[NSVisualEffectView alloc] initWithFrame:root.bounds]];
      void *a = NULL, *b = NULL;
      int aFlags = mixed ? MB_EMBED_WINDOW_CLICK_THROUGH : 0;
      if (order == 0) {
        assert(iv_mac_attach((__bridge void *)root, input, aFlags, &a) == IV_OK);
        assert(iv_mac_attach((__bridge void *)root, input, 0, &b) == IV_OK);
      } else {
        assert(iv_mac_attach((__bridge void *)root, input, 0, &b) == IV_OK);
        assert(iv_mac_attach((__bridge void *)root, input, aFlags, &a) == IV_OK);
      }
      iv_mac_set_hit_rects(a, farRect, 1);
      [hidWin.contentView addSubview:root];
      hidWin.sawIgnoresMouseYes = NO;
      root.hidden = YES;
      assert(!hidWin.sawIgnoresMouseYes && hidWin.ignoresMouseEvents == NO);
      hidWin.sawIgnoresMouseYes = NO;
      root.hidden = NO;
      assert(!hidWin.sawIgnoresMouseYes && hidWin.ignoresMouseEvents == NO);
      iv_mac_detach(b);
      iv_mac_detach(a);
      assert(hidWin.ignoresMouseEvents == NO);
      [hidWin close];
    }
  }

  // E) Opaque or titled windows never toggle ignoresMouseEvents even with MB_EMBED_WINDOW_CLICK_THROUGH.
  IVTestWindow *opaqueWin = make_overlay_window(NSWindowStyleMaskBorderless, YES);
  void *opaqueView = NULL;
  assert(iv_mac_attach((__bridge void *)opaqueWin.contentView, input, MB_EMBED_WINDOW_CLICK_THROUGH, &opaqueView) == IV_OK);
  iv_mac_set_hit_rects(opaqueView, farRect, 1);
  assert(opaqueWin.ignoresMouseEvents == NO);
  iv_mac_detach(opaqueView);
  [opaqueWin close];

  IVTestWindow *titledWin = make_overlay_window(NSWindowStyleMaskTitled, NO);
  void *titledView = NULL;
  assert(iv_mac_attach((__bridge void *)titledWin.contentView, input, MB_EMBED_WINDOW_CLICK_THROUGH, &titledView) == IV_OK);
  iv_mac_set_hit_rects(titledView, farRect, 1);
  assert(titledWin.ignoresMouseEvents == NO);
  iv_mac_detach(titledView);
  [titledWin close];

  // F) Replacing w.contentView immediately restores ignoresMouseEvents and stays NO after detach/clear.
  IVTestWindow *repWin = make_overlay_window(NSWindowStyleMaskBorderless, NO);
  [repWin.contentView addSubview:[[NSVisualEffectView alloc] initWithFrame:repWin.contentView.bounds]];
  void *repView = NULL;
  assert(iv_mac_attach((__bridge void *)repWin.contentView, input, MB_EMBED_WINDOW_CLICK_THROUGH, &repView) == IV_OK);
  iv_mac_set_hit_rects(repView, farRect, 1);
  assert(repWin.ignoresMouseEvents == YES);
  repWin.contentView = [[NSButton alloc] initWithFrame:repWin.contentView.bounds];
  assert(repWin.ignoresMouseEvents == NO);
  iv_mac_set_hit_rects(repView, NULL, 0);
  assert(repWin.ignoresMouseEvents == NO);
  iv_mac_detach(repView);
  assert(repWin.ignoresMouseEvents == NO);
  [repWin close];

  // G) Runtime NSGlassEffectView / NSGlassEffectContainerView (macOS 26+): denied without flag, allowed with flag.
  Class glassCls = NSClassFromString(@"NSGlassEffectView");
  Class glassContainerCls = NSClassFromString(@"NSGlassEffectContainerView");
  if (glassCls) {
    [vev removeFromSuperview];
    NSView *glass = [[glassCls alloc] initWithFrame:content.bounds];
    NSView *glassContent = [[NSView alloc] initWithFrame:content.bounds];
    [glass setValue:glassContent forKey:@"contentView"];
    [content addSubview:glass];
    [glass layoutSubtreeIfNeeded];
    void *glassSib = NULL;
    assert(iv_mac_attach((__bridge void *)content, input, 0, &glassSib) == IV_OK);
    iv_mac_set_hit_rects(glassSib, farRect, 1);
    assert(win.ignoresMouseEvents == NO);
    iv_mac_flags(glassSib, MB_EMBED_WINDOW_CLICK_THROUGH);
    assert(win.ignoresMouseEvents == YES);
    iv_mac_set_hit_rects(glassSib, allRect, 1);
    assert(win.ignoresMouseEvents == NO);
    iv_mac_detach(glassSib);
    assert(win.ignoresMouseEvents == NO);

    void *glassInner = NULL;
    assert(iv_mac_attach((__bridge void *)glassContent, input, MB_EMBED_WINDOW_CLICK_THROUGH, &glassInner) == IV_OK);
    iv_mac_set_hit_rects(glassInner, farRect, 1);
    assert(win.ignoresMouseEvents == YES);
    iv_mac_detach(glassInner);
    assert(win.ignoresMouseEvents == NO);
    [glass removeFromSuperview];

    if (glassContainerCls) {
      NSView *container = [[glassContainerCls alloc] initWithFrame:content.bounds];
      NSView *nestedGlass = [[glassCls alloc] initWithFrame:content.bounds];
      NSView *nestedContent = [[NSView alloc] initWithFrame:content.bounds];
      [nestedGlass setValue:nestedContent forKey:@"contentView"];
      [container setValue:nestedGlass forKey:@"contentView"];
      [content addSubview:container];
      [container layoutSubtreeIfNeeded];
      void *containerInner = NULL;
      assert(iv_mac_attach((__bridge void *)nestedContent, input, MB_EMBED_WINDOW_CLICK_THROUGH, &containerInner) == IV_OK);
      iv_mac_set_hit_rects(containerInner, farRect, 1);
      assert(win.ignoresMouseEvents == YES);
      iv_mac_detach(containerInner);
      assert(win.ignoresMouseEvents == NO);
      [container removeFromSuperview];
    }
  } else {
    [vev removeFromSuperview];
  }
  [win close];
  printf("overlay window click-through flag: opt-in, guards, replace, dual-wrap, glass=%d ok\n", glassCls != Nil);
}

static void test_input(void) {
  NSView *parent = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 100, 80)];
  NSArray *tree = @[parent];
  iv_mac_input input = {.struct_size = sizeof(input), .abi_version = IV_WIRE_V1,
    .context = (__bridge void *)tree, .hit = hit, .event = pointer_event, .text = text, .focus = focused, .children = children};
  void *view;
  assert(iv_mac_attach((__bridge void *)parent, &input, MB_EMBED_CLICK_THROUGH, &view) == IV_OK);
  NSView<NSTextInputClient> *v = (__bridge NSView<NSTextInputClient> *)view;
  NSPoint p = NSMakePoint(20, 20);
  assert(![v hitTest:p] && !v.window && !v.wantsLayer);
  iv_mac_flags(view, MB_EMBED_NON_ACTIVATING);
  assert(!v.acceptsFirstResponder && [v hitTest:p] == v && ![v hitTest:NSMakePoint(70, 20)]);
  iv_mac_flags(view, 0);
  assert([v becomeFirstResponder] && focus && v.accessibilityChildren == tree);
  test_hover(v);
  // Per-region hit rects (top-left coords on 100x80 unflipped view: top-left y in [10, 30]
  // maps to AppKit bottom-left y in [50, 70]): points inside hit rect accept hitTest:,
  // points outside reject hitTest:, yet pointer moves outside are still forwarded; clearing restores.
  double hr[4] = {10.0, 10.0, 20.0, 20.0};
  iv_mac_set_hit_rects(view, hr, 1);
  assert([v hitTest:NSMakePoint(15, 65)] == v);
  assert([v hitTest:NSMakePoint(35, 65)] == nil);
  int movesBefore = moves;
  [v mouseMoved:mouse_event(NSEventTypeMouseMoved, 35)];
  assert(moves == movesBefore + 1);
  // Deduplicate same-timestamp mouseMoved: delivery on hit-rect view (even if live cursor moved 1pt).
  NSEvent *mvDup1 = [NSEvent mouseEventWithType:NSEventTypeMouseMoved location:NSMakePoint(35, 65)
      modifierFlags:0 timestamp:42.5 windowNumber:0 context:nil eventNumber:0 clickCount:0 pressure:0];
  NSEvent *mvDup2 = [NSEvent mouseEventWithType:NSEventTypeMouseMoved location:NSMakePoint(36, 65)
      modifierFlags:0 timestamp:42.5 windowNumber:0 context:nil eventNumber:0 clickCount:0 pressure:0];
  [v mouseMoved:mvDup1];
  [v mouseMoved:mvDup2];
  assert(moves == movesBefore + 2);
  iv_mac_set_hit_rects(view, NULL, 0);
  assert([v hitTest:NSMakePoint(35, 65)] == v);
  iv_mac_ime(view, "abc", 3, 1, 1, 1, 2, 3, 4);
  [v setMarkedText:@"字" selectedRange:NSMakeRange(1, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
  assert(v.hasMarkedText && v.markedRange.location == 1 && v.selectedRange.location == 2);
  [v unmarkText];
  assert(!v.hasMarkedText && edits == 2);
  assert([[[v attributedSubstringForProposedRange:NSMakeRange(0, 3) actualRange:NULL] string] isEqual:@"a字c"]);
  assert([v resignFirstResponder] && !focus);
  iv_mac_detach(view);
  assert(!v.superview);

  // 1) Detach & hide/unhide while pointer is outside hit rects must restore host window ignoresMouseEvents.
  IVTestWindow *hostWin = [[IVTestWindow alloc] initWithContentRect:NSMakeRect(0, 0, 100, 80)
                                                  styleMask:NSWindowStyleMaskBorderless
                                                    backing:NSBackingStoreBuffered
                                                      defer:NO];
  hostWin.releasedWhenClosed = NO;
  hostWin.opaque = NO;
  NSView *winContent = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 100, 80)];
  hostWin.contentView = winContent;
  hostWin.ignoresMouseEvents = NO;
  void *wview = NULL;
  assert(iv_mac_attach((__bridge void *)winContent, &input, 0, &wview) == IV_OK);
  NSView *wv = (__bridge NSView *)wview;
  double farRect[4] = {-100000.0, -100000.0, 1.0, 1.0};
  iv_mac_set_hit_rects(wview, farRect, 1);
  assert(hostWin.ignoresMouseEvents == YES);
  // Hiding the sole hit-rect view restores original ignoresMouseEvents = NO; unhiding re-applies YES.
  wv.hidden = YES;
  assert(hostWin.ignoresMouseEvents == NO);
  wv.hidden = NO;
  assert(hostWin.ignoresMouseEvents == YES);
  // Attaching a normal clickable sibling keeps host window clickable (ignoresMouseEvents == NO).
  void *sibling = NULL;
  assert(iv_mac_attach((__bridge void *)winContent, &input, 0, &sibling) == IV_OK);
  assert(hostWin.ignoresMouseEvents == NO);
  iv_mac_detach(sibling);
  assert(hostWin.ignoresMouseEvents == YES);
  // Detaching the hit-rect view restores hostWin.ignoresMouseEvents = NO.
  iv_mac_detach(wview);
  assert(hostWin.ignoresMouseEvents == NO);

  // 2) Host window with initial ignoresMouseEvents = YES restores to YES when cleared/detached.
  hostWin.ignoresMouseEvents = YES;
  void *wview2 = NULL;
  assert(iv_mac_attach((__bridge void *)winContent, &input, 0, &wview2) == IV_OK);
  iv_mac_set_hit_rects(wview2, farRect, 1);
  assert(hostWin.ignoresMouseEvents == YES);
  iv_mac_set_hit_rects(wview2, NULL, 0);
  assert(hostWin.ignoresMouseEvents == YES);
  iv_mac_detach(wview2);
  assert(hostWin.ignoresMouseEvents == YES);

  // 3) Dual hit-rect views on one window: view A (x in [36, 100)) and view B (x in [0, 36)), driven through the
  // NSEvent local monitor iv_mac.m really registers (captured by swizzling the NSEvent class methods).
  hostWin.ignoresMouseEvents = NO;
  [hostWin orderFront:nil];
  hostWin.fakeOcclusion = YES;
  hostWin.testVisible = NO;
  NSArray *treeA = @[parent], *treeB = @[parent];
  iv_mac_input inputA = input, inputB = input;
  inputA.context = (__bridge void *)treeA;
  inputB.context = (__bridge void *)treeB;
  ctxA = inputA.context;
  ctxB = inputB.context;
  void *viewA = NULL, *viewB = NULL;
  assert(iv_mac_attach((__bridge void *)winContent, &inputA, 0, &viewA) == IV_OK);
  assert(iv_mac_attach((__bridge void *)winContent, &inputB, 0, &viewB) == IV_OK);
  NSView *vA = (__bridge NSView *)viewA;
  NSView *vB = (__bridge NSView *)viewB;
  double rectA[4] = {36.0, 0.0, 64.0, 80.0};
  double rectB[4] = {0.0, 0.0, 36.0, 80.0};
  hit_spy_install();
  iv_mac_set_hit_rects(viewA, rectA, 1);
  assert(local_adds == 1 && spy_local_handler && spy_local_token);
  iv_mac_set_hit_rects(viewB, rectB, 1);
  assert(local_adds == 1 && !local_removes);
  hit_spy_restore_add();
  NSEventMask wanted = NSEventMaskMouseMoved | NSEventMaskLeftMouseDragged | NSEventMaskLeftMouseUp;
  assert((spy_local_mask & wanted) == wanted);
  assert([winContent hitTest:NSMakePoint(35, 40)] == vB);
  assert([winContent hitTest:NSMakePoint(36, 40)] == vA);
  assert([winContent hitTest:NSMakePoint(40, 40)] == vA);
  NSInteger win = hostWin.windowNumber;
  // Window-level click-through follows the pointer across the 1 pt A/B seam and past both views. Occluded, the
  // monitor still updates it but forwards no passive moves; the rest runs visible.
  view_counts_reset();
  assert(monitor(NSEventTypeMouseMoved, 150, 99.5, win).window == hostWin);
  assert(hostWin.ignoresMouseEvents == YES && !movesA && !movesB && !exitsA && !exitsB);
  monitor(NSEventTypeMouseMoved, 35, 100.0, win);
  assert(hostWin.ignoresMouseEvents == NO && !movesA && !movesB && !exitsA && !exitsB);
  hostWin.testVisible = YES;
  monitor(NSEventTypeMouseMoved, 36, 100.5, win);
  assert(hostWin.ignoresMouseEvents == NO);
  monitor(NSEventTypeMouseMoved, 40, 100.75, win);
  assert(hostWin.ignoresMouseEvents == NO);
  monitor(NSEventTypeMouseMoved, 150, 100.875, win);
  assert(hostWin.ignoresMouseEvents == YES);
  monitor(NSEventTypeMouseMoved, 35, 100.9375, win);
  assert(hostWin.ignoresMouseEvents == NO);
  // Park the pointer outside both views so A and B start with no passive hover.
  monitor(NSEventTypeMouseMoved, 150, 101.0, win);
  monitor(NSEventTypeMouseMoved, 150, 101.5, win);
  assert(hostWin.ignoresMouseEvents == YES);
  for (int responder = 0; responder < 2; ++responder) {
    if (responder) assert([hostWin makeFirstResponder:vA] && hostWin.firstResponder == vA);
    else assert([hostWin makeFirstResponder:vB] && hostWin.firstResponder == vB && hostWin.firstResponder != vA);
    NSTimeInterval t = 200.0 + responder * 10.0;
    // x=35 (inside B, outside A): the monitor forwards one passive move to A; AppKit's own same-timestamp
    // deliveries to B (the hit view) and A (behind it) add nothing more.
    view_counts_reset();
    NSEvent *e35 = monitor(NSEventTypeMouseMoved, 35, t, win);
    assert(hostWin.ignoresMouseEvents == NO);
    assert(movesA == 1 && movesB == 0);
    [vB mouseMoved:e35];
    [vB mouseMoved:e35];
    [vA mouseMoved:e35];
    assert(movesA == 1 && movesB == 1 && !exitsA && !exitsB);
    // x=36 (inside A, outside B): the monitor forwards one passive move to B. A leaves passive hover for its hit
    // rect: without focus AppKit will not deliver the move, so the monitor sends it; with A focused AppKit delivers
    // it, so the monitor holds back and A's own mouseMoved: is the single move.
    view_counts_reset();
    NSEvent *e36 = monitor(NSEventTypeMouseMoved, 36, t + 1.0, win);
    assert(hostWin.ignoresMouseEvents == NO);
    assert(movesB == 1 && movesA == (responder ? 0 : 1));
    [vA mouseMoved:e36];
    [vA mouseMoved:e36];
    assert(movesA == 1 && movesB == 1 && !exitsA && !exitsB);
    // x=150 (outside both views): B, still passively hovered, gets exactly one MouseExited; a second move outside
    // sends none.
    view_counts_reset();
    monitor(NSEventTypeMouseMoved, 150, t + 2.0, win);
    assert(hostWin.ignoresMouseEvents == YES);
    assert(exitsB == 1 && !movesA && !movesB && !exitsA);
    monitor(NSEventTypeMouseMoved, 150, t + 3.0, win);
    assert(hostWin.ignoresMouseEvents == YES);
    assert(exitsB == 1 && !movesA && !movesB && !exitsA);
  }
  // A press on A's hit rect starts a drag: the window stays clickable and A takes hits outside its rect until a
  // LeftMouseUp reaching the monitor ends it.
  assert([vA hitTest:NSMakePoint(10, 40)] == nil);
  [vA mouseDown:[NSEvent mouseEventWithType:NSEventTypeLeftMouseDown location:NSMakePoint(40, 40) modifierFlags:0
      timestamp:300.0 windowNumber:win context:nil eventNumber:0 clickCount:1 pressure:1]];
  assert([vA hitTest:NSMakePoint(10, 40)] == vA);
  monitor(NSEventTypeLeftMouseDragged, 150, 300.5, win);
  assert(hostWin.ignoresMouseEvents == NO && [vA hitTest:NSMakePoint(10, 40)] == vA);
  monitor(NSEventTypeLeftMouseUp, 150, 301.0, win);
  assert(hostWin.ignoresMouseEvents == YES && [vA hitTest:NSMakePoint(10, 40)] == nil);
  // Detaching every hit-rect view removes the local monitor and restores the window's own click handling.
  iv_mac_detach(viewA);
  assert(!local_removes);
  monitor(NSEventTypeMouseMoved, 150, 302.0, win);
  assert(hostWin.ignoresMouseEvents == YES && !local_removes);
  iv_mac_detach(viewB);
  assert(local_removes == 1 && local_adds == 1);
  assert(hostWin.ignoresMouseEvents == NO);
  hit_spy_restore_remove();
  hostWin.fakeOcclusion = NO;
  ctxA = ctxB = NULL;
  [hostWin close];

  test_window_click_through_flag(&input);

  puts("headless view: input, focus, hit policy, accessibility, IME ok");
}

enum { FULL = IV_FULL_RESOURCES | IV_FULL_FRAME };
static iv_bounds bounds = {12.25f, 21.25f, 183.5f, 119.5f, 4, 4, 4, 4, 2};
static uint8_t packet[IV_MAX_BYTES];
static float scene[3 * IV_INSTANCE_FLOATS], decoded[3 * IV_INSTANCE_FLOATS];

static void glyph(int index, int upload) {
  int key = pion_host_text_key(index ? "B" : "A", 1, 18, 500, 0);
  double metrics[7];
  mb_host_glyph(key, metrics);
  assert(metrics[2] > 0 && metrics[3] > 0 && !metrics[6]);
  int x = index * 256;
  if (upload) mb_host_glyph_put(key, x, 0);
  float *q = scene + index * IV_INSTANCE_FLOATS;
  q[0] = 4 + index * 25; q[1] = 8; q[2] = metrics[2]; q[3] = metrics[3]; q[5] = 1;
  q[8] = q[9] = q[10] = q[11] = 1;
  q[12] = x; q[14] = q[2] * 2; q[15] = q[3] * 2; q[18] = 96; q[19] = 48;
}

static void run(const char *path, iv_host *h, unsigned epoch, uint64_t ticket) {
  NSTask *task = [NSTask new];
  task.executableURL = [NSURL fileURLWithPath:@(path)];
  task.arguments = @[@(epoch).stringValue];
  NSPipe *requests = [NSPipe pipe], *answers = [NSPipe pipe];
  task.standardInput = requests;
  task.standardOutput = answers;
  dispatch_semaphore_t done = dispatch_semaphore_create(0);
  task.terminationHandler = ^(NSTask *finished) {
    (void)finished;
    dispatch_semaphore_signal(done);
  };
  assert([task launchAndReturnError:NULL]);
  static NSData *reference, *initial;
  static uint32_t previous;
  static iv_gpu_lease stale;
  iv_base base = {epoch, epoch, 0, 1, 0, 0};
  for (unsigned j = 1; j <= (epoch == 1 ? 4 : 1); ++j) {
    iv_frame f;
    assert(iv_host_begin(h, 0, &bounds, &f) == IV_OK);
    assert(f.width == 384 && f.height == 256 && f.origin_x == 8 && f.origin_y == 17);
    assert(f.logical_width == 192 && f.logical_height == 128 && f.ticket == ticket);
    assert(f.atlas_generation == mb_host_atlas_generation());
    if (j == 1) assert(f.atlas_generation > previous);
    else assert(previous == f.atlas_generation);
    int moved = previous != f.atlas_generation;
    previous = f.atlas_generation;
    int first = epoch == 1 && j == 1;
    int delta = epoch == 1 && j == 2;
    if (first) {
      uint8_t image[16] = {0, 0, 255, 255, 0, 0, 255, 255, 0, 0, 255, 255, 0, 0, 255, 255};
      iv_update u = {42, IV_BGRA8_PREMUL, {0, 0, 2, 2}, sizeof(image), image};
      assert(iv_host_image(h, &u) == IV_OK);
    } else if (delta) {
      uint8_t patch[4] = {255, 0, 0, 255};
      iv_update u = {42, IV_BGRA8_PREMUL, {1, 1, 1, 1}, 4, patch};
      assert(iv_host_image(h, &u) == IV_OK);
      f.damage_count = 1;
      f.damage[0] = (iv_rect){50, 0, 142, 96};
    }
    glyph(0, moved);
    if (!first) glyph(1, delta || moved);
    f.instance_count = first ? 2 : 3;
    float *p = scene + (f.instance_count - 1) * IV_INSTANCE_FLOATS;
    memset(p, 0, IV_INSTANCE_FLOATS * sizeof(float));
    p[0] = 60; p[1] = 6; p[2] = p[3] = 28; p[5] = 4;
    p[8] = p[9] = p[10] = p[11] = p[14] = p[15] = 1;
    p[18] = 96; p[19] = 48; p[20] = 42;
    f.clear[3] = 1;
    iv_gpu_lease lease;
    size_t n;
    size_t capacity = sizeof(scene) / sizeof(float);
    assert(iv_host_encode(h, &f, scene, capacity, packet, 1, &n, &lease) == IV_NO_SPACE);
    assert(iv_host_encode(h, &f, scene, capacity, packet, sizeof(packet), &n, &lease) == IV_OK);
    iv_frame wire = {.struct_size = sizeof(wire)};
    assert(iv_wire_decode(packet, n, &base, &wire, decoded, capacity) == IV_OK);
    assert(wire.ticket == ticket && wire.serial == j && wire.instance_count == f.instance_count);
    if (delta) {
      assert(!wire.flags && wire.base_serial == 1 && wire.update_count == 2);
      assert(wire.updates[0].id == IV_ATLAS_MASK && wire.updates[0].rect.x == 256);
      assert(wire.updates[1].id == 42 && wire.updates[1].rect.y == 1 && wire.updates[1].length == 8);
    } else if (j == 3) assert(!wire.update_count);
    else assert(wire.flags == FULL && wire.update_count == (first ? 2 : 3));
    base.serial = j;
    base.atlas_generation = wire.atlas_generation;
    uint32_t len = (uint32_t)n;
    [requests.fileHandleForWriting writeData:[NSData dataWithBytes:&len length:sizeof(len)]];
    [requests.fileHandleForWriting writeData:[NSData dataWithBytes:packet length:n]];
    NSData *hash = [answers.fileHandleForReading readDataOfLength:32];
    assert(hash.length == 32);
    printf("epoch=%u serial=%u atlas=%u flags=%u updates=%u ", epoch, j, previous, wire.flags, wire.update_count);
    if (j == 3) printf("cancelled");
    else {
      printf("sha256=");
      for (int i = 0; i < 32; ++i) printf("%02x", ((const uint8_t *)hash.bytes)[i]);
    }
    puts("");
    assert(!iv_host_take(h));
    if (first) initial = hash;
    else if (delta) { reference = hash; assert(![hash isEqual:initial]); }
    else if (j == 3) assert([hash isEqual:[NSMutableData dataWithLength:32]]);
    else assert([reference isEqual:hash]);
    if (epoch == 2) {
      iv_host_presented(h, &stale);
      iv_host_retire(h, &stale, IV_HIDDEN);
      assert(iv_host_begin(h, 0, &bounds, &f) == IV_NO_SPACE && !iv_host_take(h));
      // Simulate the compositor's separate visible presentation notification.
      iv_host_presented(h, &lease);
      assert(iv_host_take(h) == ticket && !iv_host_take(h));
    }
    if (first) stale = lease;
    iv_host_retire(h, &lease, j == 3 ? IV_CANCELED : epoch == 1 ? IV_HIDDEN : IV_RELEASED);
    iv_host_presented(h, &lease);
    assert(!iv_host_take(h) && !graphics());
  }
  [requests.fileHandleForWriting closeFile];
  // Join after the exit notification so waitUntilExit need not poll the run loop.
  dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
  [task waitUntilExit];
  assert(task.terminationStatus == 0);
}

static void test_lifecycle(iv_host *h) {
  iv_host *second;
  assert(iv_host_create(2, 2, 1, &second) == IV_OK);
  iv_frame f;
  iv_gpu_lease leases[IV_SLOTS], lease;
  size_t n;
  iv_bounds invalid = bounds;
  invalid.left = NAN;
  assert(iv_host_begin(second, 0, &invalid, &f) == IV_INVALID);
  invalid = bounds;
  invalid.width = IV_MAX_SIDE;
  assert(iv_host_begin(second, 0, &invalid, &f) == IV_LIMIT);
  assert(iv_host_begin(second, IV_SLOTS, &bounds, &f) == IV_INVALID);
  assert(iv_host_begin(second, 0, &bounds, &f) == IV_OK && f.serial == 1);
  assert(iv_host_begin(h, 0, &bounds, &f) == IV_NO_SPACE);
  float bad[IV_INSTANCE_FLOATS] = {0};
  f.instance_count = 1;
  bad[5] = NAN;
  assert(iv_host_encode(second, &f, bad, IV_INSTANCE_FLOATS, packet, sizeof(packet), &n, &lease) == IV_INVALID);
  bad[5] = 13;
  bad[12] = 1;
  bad[14] = INFINITY;
  assert(iv_host_encode(second, &f, bad, IV_INSTANCE_FLOATS, packet, sizeof(packet), &n, &lease) == IV_INVALID);
  f.instance_count = IV_MAX_INSTANCES + 1;
  assert(iv_host_encode(second, &f, bad, IV_INSTANCE_FLOATS, packet, sizeof(packet), &n, &lease) == IV_LIMIT);
  assert(!n);
  iv_host_abort(second);

  uint8_t pixel[4] = {0, 0, 0, 255};
  iv_update update = {42, IV_BGRA8_PREMUL, {0, 0, 1, 1}, 4, pixel};
  assert(iv_host_image(second, &update) == IV_OK);
  update.rect.x = UINT32_MAX;
  assert(iv_host_image(second, &update) == IV_INVALID);
  uint64_t ticket = iv_host_request(second);
  iv_base base = {2, 1, 0, 2, 0, 0};
  for (unsigned slot = 0; slot < IV_SLOTS; ++slot) {
    assert(iv_host_begin(second, slot, &bounds, &f) == IV_OK && f.serial == slot + 1);
    assert(iv_host_encode(second, &f, NULL, 0, packet, sizeof(packet), &n, &leases[slot]) == IV_OK);
    iv_frame wire = {.struct_size = sizeof(wire)};
    assert(iv_wire_decode(packet, n, &base, &wire, NULL, 0) == IV_OK);
    assert(wire.ticket == ticket);
    if (!slot) {
      assert(wire.flags == FULL && wire.update_count == 3 && wire.updates[2].id == 42);
      assert(wire.updates[2].length == 4 && !memcmp(wire.updates[2].pixels, pixel, 4));
    } else assert(!wire.update_count);
    base.serial = wire.serial;
    base.atlas_generation = wire.atlas_generation;
  }
  lease = leases[0];
  ++lease.generation;
  iv_host_presented(second, &lease);
  iv_host_retire(second, &lease, IV_HIDDEN);
  assert(!iv_host_take(second) && iv_host_begin(second, 0, &bounds, &f) == IV_NO_SPACE);
  iv_host_cancel(second, ticket);
  for (int j = IV_SLOTS - 1; j >= 0; --j) {
    iv_host_presented(second, &leases[j]);
    iv_host_retire(second, &leases[j], IV_HIDDEN);
    assert(!iv_host_take(second));
  }
  assert(iv_host_begin(second, 0, &bounds, &f) == IV_OK);
  ticket = iv_host_request(second);
  assert(iv_host_encode(second, &f, NULL, 0, packet, sizeof(packet), &n, &lease) == IV_OK);
  iv_host_presented(second, &lease);
  assert(!iv_host_take(second));
  iv_host_retire(second, &lease, IV_RELEASED);
  assert(iv_host_begin(second, 0, &bounds, &f) == IV_OK && f.ticket == ticket);
  assert(iv_host_encode(second, &f, NULL, 0, packet, sizeof(packet), &n, &lease) == IV_OK);
  iv_host_presented(second, &lease);
  iv_host_cancel(second, ticket);
  assert(!iv_host_take(second));
  iv_host_retire(second, &lease, IV_RELEASED);
  ticket = iv_host_request(second);
  assert(iv_host_begin(second, 0, &bounds, &f) == IV_OK);
  assert(iv_host_encode(second, &f, NULL, 0, packet, sizeof(packet), &n, &lease) == IV_OK);
  iv_host_presented(second, &lease);
  iv_host_retire(second, &lease, IV_RELEASED);
  assert(iv_host_bind(second, 2, 2) == IV_OK);
  assert(iv_host_take(second) == ticket && !iv_host_take(second));
  iv_host_destroy(second);
  puts("bounds, failed encode, abort, isolated resources, three slots, stale releases and receipts: ok");
}

static void test_image_slots(void) {
  iv_host *h;
  iv_gpu_lease l;
  iv_frame f, w = {.struct_size = sizeof(w)};
  size_t n;
  uint8_t px[4] = {1, 2, 3, 255};
  iv_update image = {1, IV_BGRA8_PREMUL, {0, 0, 1, 1}, 4, px}, drop = {.format = IV_DROP};
  assert(iv_host_create(2, 5, 1, &h) == IV_OK);
  for (unsigned i = 1; i <= 300; ++i) {
    image.id = drop.id = i;
    assert(iv_host_image(h, &image) == IV_OK);
    assert(iv_host_image(h, &drop) == IV_OK);
  }
  image.id = 1;
  assert(iv_host_image(h, &image) == IV_OK);
  image.id = 2;
  assert(iv_host_image(h, &image) == IV_OK);
  assert(iv_host_begin(h, 0, &bounds, &f) == IV_OK);
  assert(iv_host_encode(h, &f, NULL, 0, packet, sizeof(packet), &n, &l) == IV_OK);
  iv_host_retire(h, &l, IV_RELEASED);
  // Also reclaim never-sent images after the initial replay.
  for (unsigned i = 3; i <= 302; ++i) {
    image.id = drop.id = i;
    assert(iv_host_image(h, &image) == IV_OK);
    assert(iv_host_image(h, &drop) == IV_OK);
  }
  drop.id = 1;
  assert(iv_host_image(h, &drop) == IV_OK);
  assert(iv_host_bind(h, 2, 2) == IV_OK);
  drop.id = 2;
  assert(iv_host_image(h, &drop) == IV_OK);
  for (image.id = 3; image.id < 3 + IV_MAX_UPDATES; ++image.id)
    assert(iv_host_image(h, &image) == IV_OK);
  assert(iv_host_begin(h, 0, &bounds, &f) == IV_OK);
  assert(iv_host_encode(h, &f, NULL, 0, packet, sizeof(packet), &n, &l) == IV_OK);
  iv_base base = {2, 2, l.serial, 5, f.atlas_generation, 0};
  iv_host_retire(h, &l, IV_RELEASED);
  drop.id = 3;
  assert(iv_host_image(h, &drop) == IV_OK);
  assert(iv_host_begin(h, 0, &bounds, &f) == IV_OK);
  f.damage_count = 1;
  f.damage[0] = (iv_rect){0, 0, 1, 1};
  assert(iv_host_encode(h, &f, NULL, 0, packet, sizeof(packet), &n, &l) == IV_OK);
  assert(iv_wire_decode(packet, n, &base, &w, NULL, 0) == IV_OK && !w.flags);
  assert(w.update_count == 1 && w.updates[0].id == 3 && w.updates[0].format == IV_DROP);
  iv_host_retire(h, &l, IV_RELEASED);
  assert(iv_host_image(h, &image) == IV_OK);
  iv_host_destroy(h);
  puts("unsent, rebound and delivered image drops: ok");
}

static void test_replay_limits(void) {
  iv_host *h;
  iv_gpu_lease l;
  iv_frame f, w = {.struct_size = sizeof(w)};
  size_t n;
  uint8_t px[] = {255, 0, 0, 255};
  iv_update image = {42, IV_BGRA8_PREMUL, {0, 0, 1, 1}, 4, px}, drop = {.id = 42, .format = IV_DROP};
  iv_base base = {2, 1, 0, 3, 0, 0};
  assert(iv_host_create(2, 3, 1, &h) == IV_OK);
  assert(iv_host_image(h, &image) == IV_OK);
  uint64_t ticket = iv_host_request(h);
  assert(iv_host_begin(h, 0, &bounds, &f) == IV_OK);
  for (unsigned y = 0; y < 2048; ++y)
    for (unsigned x = 0; x < 2048; ++x)
      packet[y * 2048 + x] = y / 128 * 16 + x / 128;
  assert(pion_host_atlas_put(0, 0, 2048, 2048, packet, 2048 * 2048));
  double metrics[7];
  int key = pion_host_text_key("😀", 4, 18, 500, 0);
  mb_host_glyph(key, metrics);
  assert(metrics[6]);
  mb_host_glyph_put(key, 16384, 0);
  assert(iv_host_encode(h, &f, NULL, 0, packet, sizeof(packet), &n, &l) == IV_OK);
  assert(iv_wire_decode(packet, n, &base, &w, NULL, 0) == IV_OK && w.flags == FULL);
  assert(w.update_count == 66 && w.ticket == ticket);
  for (unsigned i = 0; i < 64; ++i) {
    iv_update u = w.updates[i];
    assert(u.id == IV_ATLAS_MASK && u.rect.width == 256 && u.rect.height == 256);
    assert(u.rect.x == i % 8 * 256 && u.rect.y == i / 8 * 256);
    for (unsigned y = 0; y < 256; y += 128)
      for (unsigned x = 0; x < 256; x += 128)
        assert(u.pixels[y * 256 + x] == (u.rect.y + y) / 128 * 16 + (u.rect.x + x) / 128);
  }
  iv_update color = w.updates[64];
  assert(color.id == IV_ATLAS_COLOR && color.rect.width == 128 && color.rect.height > 0 && color.rect.height <= 128);
  unsigned alpha = 0;
  for (unsigned i = 3; i < color.length; i += 4) alpha |= color.pixels[i];
  assert(alpha && w.updates[65].id == 42 && !memcmp(w.updates[65].pixels, px, 4));
  base.serial = l.serial;
  base.atlas_generation = f.atlas_generation;
  iv_host_retire(h, &l, IV_RELEASED);

  iv_update extra = {100, IV_BGRA8_PREMUL, {0, 0, 1024, 1024}, 4194304, packet};
  assert(iv_host_image(h, &extra) == IV_LIMIT);
  extra = image;
  for (extra.id = 100; extra.id < 290; ++extra.id) assert(iv_host_image(h, &extra) == IV_OK);
  assert(iv_host_image(h, &extra) == IV_LIMIT);
  assert(iv_host_begin(h, 0, &bounds, &f) == IV_OK);
  f.damage_count = 1;
  f.damage[0] = (iv_rect){0, 0, 1, 1};
  for (unsigned i = 0; i < 64; ++i)
    assert(pion_host_atlas_put(i % 8 * 256, i / 8 * 256, 1, 1, px, 1));
  mb_host_glyph(key, metrics);
  mb_host_glyph_put(key, 16384, 0);
  assert(iv_host_image(h, &drop) == IV_OK && iv_host_image(h, &image) == IV_OK);
  assert(iv_host_encode(h, &f, NULL, 0, packet, 1, &n, &l) == IV_NO_SPACE && !n);
  assert(iv_host_encode(h, &f, NULL, 0, packet, sizeof(packet), &n, &l) == IV_OK);
  assert(iv_wire_decode(packet, n, &base, &w, NULL, 0) == IV_OK && w.flags == FULL && w.serial == 2);
  assert(!w.damage_count && !w.base_serial && w.ticket == ticket && w.update_count == 256);
  assert(w.updates[0].rect.height == 256 && w.updates[0].pixels[65535] == 17);
  iv_host_retire(h, &l, IV_RELEASED);
  // No update slots remain. Refusal closes the draw and invalidates the atlas.
  assert(iv_host_begin(h, 0, &bounds, &f) == IV_OK);
  uint32_t generation = f.atlas_generation;
  assert(!pion_host_atlas_put(2048, 0, 1, 1, px, 1));
  assert(iv_host_encode(h, &f, NULL, 0, packet, sizeof(packet), &n, &l) == IV_LIMIT && !n);
  assert(iv_host_begin(h, 0, &bounds, &f) == IV_OK && f.flags == FULL);
  assert(f.atlas_generation != generation && pion_host_atlas_put(0, 0, 1, 1, px, 1));
  assert(iv_host_encode(h, &f, NULL, 0, packet, sizeof(packet), &n, &l) == IV_OK);
  iv_host_retire(h, &l, IV_RELEASED);
  iv_host_destroy(h);

  assert(iv_host_create(2, 4, 1, &h) == IV_OK);
  assert(iv_host_image(h, &image) == IV_OK);
  assert(iv_host_begin(h, 0, &bounds, &f) == IV_OK);
  assert(iv_host_encode(h, &f, NULL, 0, packet, sizeof(packet), &n, &l) == IV_OK);
  base = (iv_base){2, 1, l.serial, 4, f.atlas_generation, 0};
  iv_host_retire(h, &l, IV_RELEASED);
  assert(iv_host_begin(h, 0, &bounds, &f) == IV_OK && !f.flags);
  assert(iv_host_image(h, &drop) == IV_OK);
  // Two live images fill the packet exactly. The extra drop cannot fit.
  iv_update large = {42, IV_BGRA8_PREMUL, {0, 0, 2048, 1023}, 2048 * 1023 * 4, packet};
  iv_update tail = {43, IV_BGRA8_PREMUL, {0, 0, 1994, 1}, 1994 * 4, packet};
  assert(iv_host_image(h, &large) == IV_OK);
  iv_update over = {43, IV_BGRA8_PREMUL, {0, 0, 1995, 1}, 1995 * 4, packet};
  assert(iv_host_image(h, &over) == IV_LIMIT);
  assert(iv_host_image(h, &tail) == IV_OK);
  f.instance_count = 1;
  float rect[IV_INSTANCE_FLOATS] = {0};
  assert(iv_host_encode(h, &f, rect, IV_INSTANCE_FLOATS, packet, sizeof(packet), &n, &l) == IV_LIMIT && !n);
  f.instance_count = 0;
  assert(iv_host_encode(h, &f, NULL, 0, packet, sizeof(packet), &n, &l) == IV_OK && n == IV_MAX_BYTES);
  assert(iv_wire_decode(packet, n, &base, &w, NULL, 0) == IV_OK && w.flags == FULL && w.update_count == 2);
  assert(w.updates[0].id == 42 && w.updates[0].length == large.length);
  iv_host_retire(h, &l, IV_RELEASED);
  iv_host_destroy(h);
  puts("full replay: update count, packet bytes, same ID replacement and retry ok");
}

int main(int argc, char **argv) {
  @autoreleasepool {
    setbuf(stdout, NULL);
    assert(argc == 2 && !graphics());
    iv_host *h;
    assert(iv_host_create(1, 1, 1, &h) == IV_OK);
    uint64_t ticket = iv_host_request(h);
    run(argv[1], h, 1, ticket);
    assert(iv_host_bind(h, 2, 2) == IV_OK && iv_host_bind(h, 1, 1) == IV_STALE);
    run(argv[1], h, 2, ticket);
    test_lifecycle(h);
    iv_host_destroy(h);
    test_image_slots();
    test_replay_limits();
    printf("producer graphics footprint %lld bytes\n", graphics());
    assert(!graphics());
    // (last: it makes an AppKit NSWindow, which newer macOS counts in the graphics footprint even with nothing drawn)
    test_input();
  }
  return 0;
}
