// Exercise the desktop input client without a window server or a live IME.
#import <AppKit/AppKit.h>
#include <assert.h>

@interface TestWindow : NSResponder
@property(nonatomic, getter=isKeyWindow) BOOL keyWindow;
@property(nonatomic, weak) NSResponder *firstResponder;
@property(nonatomic) NSWindowLevel level;
@end
@implementation TestWindow
- (BOOL)makeFirstResponder:(NSResponder *)view { self.firstResponder = view; return YES; }
- (NSRect)convertRectToScreen:(NSRect)r { return NSOffsetRect(r, -1200, 40); }
@end

@interface TestContext : NSObject
@property(nonatomic) int discards, invalidations;
@end
@implementation TestContext
- (void)discardMarkedText { self.discards++; }
- (void)invalidateCharacterCoordinates { self.invalidations++; }
@end

@interface MBView : NSResponder <NSTextInputClient>
@property(nonatomic) BOOL imeActive, imeHandled;
@property(nonatomic) int32_t imeFieldSession;
@property(nonatomic) BOOL imeFocusRecoveryPending;
@property(nonatomic) NSRect caretRect, bounds;
@property(nonatomic, copy) NSString *mirror, *markedText;
@property(nonatomic) NSRange sel, markedSel;
@property(nonatomic) NSUInteger markedLen;
@property(nonatomic, strong) NSWindow *window;
@property(nonatomic, strong) TestContext *inputContext;
@end

static MBView *the_view;
static int win_active;
static BOOL may_focus;
static NSView *fake_page;
static int fake_page_wid = -1;
static NSView *mac_page_with_keys(NSWindow *w) { (void)w; return fake_page; }
static int mac_page_wid(NSWindow *w, NSView *p) { (void)w; return p == fake_page ? fake_page_wid : -1; }
static int win_slot_of(int wid) { return wid; }
static BOOL mac_slot_may_focus(int slot) { return may_focus; }
static int view_wid(MBView *v) { return 0; }
typedef NSString *moonbit_string_t;
static NSString *mb_ns_from_string(NSString *text) { return text; }
static NSMutableString *events;
static void send_text(int wid, int kind, NSString *text, int a, int b) {
  [events appendFormat:@"%d(%@,%d,%d)", kind, text, a, b];
}

@implementation MBView
- (NSRect)convertRect:(NSRect)r toView:(NSView *)target {
  assert(!target);
  return NSOffsetRect(r, 10, 20);
}
- (void)doCommandBySelector:(SEL)selector {}
#include "mac_ime.h"
@end
#include "mac_ime_host.h"

int main(void) {
  @autoreleasepool {
    MBView *v = the_view = [MBView new];
    TestWindow *window = [TestWindow new];
    TestContext *context = v.inputContext = [TestContext new];
    events = [NSMutableString string];
    NSRange unknown = NSMakeRange(NSNotFound, 0), actual;
    assert(NSEqualRects([v firstRectForCharacterRange:unknown actualRange:NULL], NSZeroRect));
    assert([v windowLevel] == NSNormalWindowLevel);
    v.window = (NSWindow *)window;
    window.level = NSStatusWindowLevel;
    assert([v windowLevel] == 25);
    window.level = NSFloatingWindowLevel;
    assert([v windowLevel] == 3);
    window.level = NSNormalWindowLevel;
    v.bounds = NSMakeRect(0, 0, 100, 50);
    window.keyWindow = YES;
    may_focus = YES;
    mb_host_set_ime(1, -5, 90, 0, 0, @"a🙂b", 4, 4);
    assert(window.firstResponder == v && context.invalidations == 1);
    NSRect rect = [v firstRectForCharacterRange:unknown actualRange:&actual];
    assert(NSEqualRanges(actual, NSMakeRange(4, 0)));
    assert(NSEqualRects(rect, NSMakeRect(-1190, 109, 1, 1)));
    v.caretRect = NSMakeRect(12, 8, 2, 16);
    rect = [v firstRectForCharacterRange:NSMakeRange(2, 5) actualRange:&actual];
    assert(NSEqualRanges(actual, NSMakeRange(2, 2)));
    assert(NSEqualRects(rect, NSMakeRect(-1178, 68, 2, 16)));

    [v insertText:@"中" replacementRange:NSMakeRange(1, 2)];
    assert([v.mirror isEqual:@"a中b"] && [events isEqual:@"3(,1,3)0(中,0,0)"]);
    [events setString:@""];
    [v setMarkedText:@"ni" selectedRange:NSMakeRange(2, 0) replacementRange:NSMakeRange(1, 1)];
    assert([[v imeText] isEqual:@"anib"] && [events isEqual:@"3(,1,2)1(ni,2,0)"]);
    [v firstRectForCharacterRange:unknown actualRange:&actual];
    assert(NSEqualRanges(actual, NSMakeRange(1, 2)));
    [events setString:@""];
    [v insertText:@"你" replacementRange:actual];
    assert([v.mirror isEqual:@"a你b"] && [events isEqual:@"0(你,0,0)"]);
    [v setMarkedText:@"ma" selectedRange:unknown replacementRange:unknown];
    [events setString:@""];
    [v insertText:@"!" replacementRange:NSMakeRange(4, 1)];
    assert([v.mirror isEqual:@"a你!"] && [events isEqual:@"1(,0,0)3(,2,3)0(!,0,0)"]);

    v.mirror = @"ab";
    v.sel = NSMakeRange(1, 0);
    [v setMarkedText:@"xy" selectedRange:unknown replacementRange:unknown];
    assert([[v imeText] isEqual:@"axyb"]);
    [events setString:@""];
    [v insertText:@"Z" replacementRange:NSMakeRange(0, 4)];
    assert([v.mirror isEqual:@"Z"] && [events isEqual:@"2(,0,0)3(,0,4)0(Z,0,0)"]);

    v.mirror = @"ab";
    v.sel = NSMakeRange(1, 0);
    [v setMarkedText:@"xy" selectedRange:unknown replacementRange:unknown];
    [events setString:@""];
    [v insertText:@"Z" replacementRange:NSMakeRange(2, 2)];
    assert([v.mirror isEqual:@"axZ"] && [events isEqual:@"2(,0,0)3(,2,4)0(Z,0,0)"]);

    [v setMarkedText:@"xy" selectedRange:unknown replacementRange:unknown];
    [events setString:@""];
    [v insertText:@"late" replacementRange:NSMakeRange(99, 1)];
    assert(!v.markedLen && [v.mirror isEqual:@"axZ"] && [events isEqual:@"1(,0,0)"]);

    mb_host_ime_let_go();
    assert(context.discards == 1);
    mb_host_ime_field_session(1);
    mb_host_ime_field_session(1);
    assert(context.discards == 2 && context.invalidations == 2);
    mb_host_set_ime(1, 0, 0, 1, 10, @"", 0, 0);
    [events setString:@""];
    v.imeHandled = NO;
    [v insertText:@"old" replacementRange:NSMakeRange(0, 3)];
    assert(v.imeHandled && !v.mirror.length && !events.length);
    v.imeHandled = NO;
    [v setMarkedText:@"old" selectedRange:unknown replacementRange:NSMakeRange(1, NSUIntegerMax)];
    assert(v.imeHandled && !v.markedLen && !events.length);

    NSResponder *control = [NSResponder new];
    for (int i = 0; i < 2; i++) {
      window.keyWindow = i != 0;
      window.firstResponder = i ? control : v;
      mb_host_set_ime(0, 0, 0, 0, 0, @"", 0, 0);
      mb_host_set_ime(1, 0, 0, 1, 10, @"", 0, 0);
      mb_host_ime_let_go();
      [v setMarkedText:@"m" selectedRange:unknown replacementRange:unknown];
      mb_host_ime_field_session(i + 2);
      assert(!v.markedLen && window.firstResponder == (i ? control : v));
      assert(context.discards == 2 && context.invalidations == 3);
    }
    assert(v.imeActive && window.firstResponder == control);
    mb_host_set_ime(1, 0, 0, 1, 10, @"", 0, 0);
    assert(window.firstResponder == control && context.invalidations == 3);
    window.firstResponder = window;
    mb_host_set_ime(1, 0, 0, 1, 10, @"", 0, 0);
    assert(window.firstResponder == window && context.invalidations == 3);
    mb_host_ime_field_session(4);
    mb_host_set_ime(1, 0, 0, 1, 10, @"", 0, 0);
    assert(window.firstResponder == v && context.invalidations == 4);
    window.firstResponder = window;
    mb_host_ime_field_session(4);
    mb_host_set_ime(1, 0, 0, 1, 10, @"", 0, 0);
    assert(window.firstResponder == window);
    mb_host_ime_field_session(-5);
    mb_host_set_ime(1, 0, 0, 1, 10, @"", 0, 0);
    assert(window.firstResponder == window);
    window.firstResponder = nil;
    mb_host_set_ime(0, 0, 0, 0, 0, @"", 0, 0);
    mb_host_set_ime(1, 0, 0, 1, 10, @"", 0, 0);
    assert(window.firstResponder == v);

    may_focus = NO;
    window.firstResponder = window;
    mb_host_set_ime(0, 0, 0, 0, 0, @"", 0, 0);
    mb_host_set_ime(1, 0, 0, 1, 10, @"", 0, 0);
    assert(window.firstResponder == window);

    // Dirty-check regressions: steady repeated calls must not invalidate character coordinates
    // or discard marked text when inactive without preedit.
    may_focus = YES;
    window.keyWindow = YES;
    window.firstResponder = v;
    mb_host_set_ime(0, 0, 0, 0, 0, @"", 0, 0);
    context.invalidations = 0;
    context.discards = 0;

    // Inactive repeat with no marked text: neither discardMarkedText nor invalidateCharacterCoordinates.
    mb_host_set_ime(0, 0, 0, 0, 0, @"", 0, 0);
    mb_host_set_ime(0, 0, 0, 0, 0, nil, 0, 0);
    assert(context.discards == 0 && context.invalidations == 0);

    // Inactive call when marked text is present still clears and discards marked text once.
    [v setMarkedText:@"ni" selectedRange:unknown replacementRange:unknown];
    assert([v hasMarkedText]);
    mb_host_set_ime(0, 0, 0, 0, 0, @"", 0, 0);
    assert(![v hasMarkedText] && context.discards == 1);
    mb_host_set_ime(0, 0, 0, 0, 0, @"", 0, 0);
    assert(context.discards == 1 && context.invalidations == 0);

    // Activate: first call invalidates once; identical repeats do not invalidate again.
    mb_host_set_ime(1, 10, 20, 2, 16, @"hello", 2, 2);
    assert(context.invalidations == 1);
    mb_host_set_ime(1, 10, 20, 2, 16, @"hello", 2, 2);
    mb_host_set_ime(1, 10, 20, 2, 16, @"hello", 2, 2);
    assert(context.invalidations == 1);

    // Each individual field change triggers exactly one invalidation.
    mb_host_set_ime(1, 14, 20, 2, 16, @"hello", 2, 2); // caretRect
    assert(context.invalidations == 2);
    mb_host_set_ime(1, 14, 20, 2, 16, @"hello", 2, 5); // sel
    assert(context.invalidations == 3);
    mb_host_set_ime(1, 14, 20, 2, 16, @"world", 2, 5); // mirror text
    assert(context.invalidations == 4);
    mb_host_set_ime(0, 14, 20, 2, 16, @"world", 2, 5); // active -> inactive
    assert(context.invalidations == 5 && context.discards == 2);
    mb_host_set_ime(0, 14, 20, 2, 16, @"world", 2, 5); // steady inactive repeat
    assert(context.invalidations == 5 && context.discards == 2);

    // WebView focus recovery matrix (3x3):
    // 1. Same-window Invar WebView holding focus yields to newly activated field.
    may_focus = YES;
    window.keyWindow = YES;
    NSView *webView = [NSView new];
    fake_page = webView;
    fake_page_wid = 0;
    win_active = 0;
    window.firstResponder = (NSResponder *)webView;
    mb_host_set_ime(1, 0, 0, 1, 10, @"", 0, 0);
    assert(window.firstResponder == v);

    // 2. Repeated draw without recoverFocus does not re-steal from the WebView.
    window.firstResponder = (NSResponder *)webView;
    mb_host_set_ime(1, 0, 0, 1, 10, @"", 0, 0);
    assert(window.firstResponder == (NSResponder *)webView);

    // 3. Cross-window WebView (different wid) must not be stolen from.
    fake_page_wid = 1;
    mb_host_ime_field_session(10);
    mb_host_set_ime(1, 0, 0, 1, 10, @"", 0, 0);
    assert(window.firstResponder == (NSResponder *)webView);

    // 4. Non-key window must not steal focus from WebView.
    fake_page_wid = 0;
    window.keyWindow = NO;
    mb_host_ime_field_session(11);
    mb_host_set_ime(1, 0, 0, 1, 10, @"", 0, 0);
    assert(window.firstResponder == (NSResponder *)webView);

    // 5. Non-activating embedded slot must not steal focus from WebView.
    window.keyWindow = YES;
    may_focus = NO;
    mb_host_ime_field_session(12);
    mb_host_set_ime(1, 0, 0, 1, 10, @"", 0, 0);
    assert(window.firstResponder == (NSResponder *)webView);

    // 6. External/non-Invar native control must never be stolen from.
    may_focus = YES;
    fake_page = nil;
    fake_page_wid = -1;
    window.firstResponder = control;
    mb_host_ime_field_session(13);
    mb_host_set_ime(1, 0, 0, 1, 10, @"", 0, 0);
    assert(window.firstResponder == control);

    puts("mac_ime_test passed");
  }
  return 0;
}
