// packages/host/native/ios_ime.h tests: iOS IME responder gating, marked-text teardown on blur, on the field's let go and on
// another field's session, and idle resign guards.
//   cc -Wall -Werror -fobjc-arc -Ipackages/host/native packages/host/tests/ios_ime_test.m -framework Foundation \
//     -framework CoreGraphics -o target/ios_ime_test && target/ios_ime_test
#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#include <stdio.h>
static double nowMs = 1000;
static double mb_now_ms(void) { return nowMs; }
#import "ios_ime.h"
#import "ios_theme_pref.h"

static int failed, checks;

#define CHECK(c)                                                      \
  do {                                                                \
    checks++;                                                         \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed = 1;                                                     \
    }                                                                 \
  } while (0)

@interface FakeImeDelegate : NSObject <MBImeDelegate>
@property(nonatomic, strong) NSMutableArray<NSString *> *events;
@property(nonatomic, copy) NSString *before, *after;
@end

@implementation FakeImeDelegate
- (instancetype)init {
  if (!(self = [super init])) return nil;
  _events = [NSMutableArray array];
  return self;
}
- (void)record:(NSString *)event view:(id<MBImeView>)v {
  CHECK(v.imeSyncDepth > 0 && !mb_ime_begin_input(v));
  [self.events addObject:event];
}
- (void)textWillChange:(id<MBImeView>)v { self.before = v.doc; [self record:@"textWillChange" view:v]; }
- (void)textDidChange:(id<MBImeView>)v { self.after = v.doc; [self record:@"textDidChange" view:v]; }
- (void)selectionWillChange:(id<MBImeView>)v { [self record:@"selectionWillChange" view:v]; }
- (void)selectionDidChange:(id<MBImeView>)v { [self record:@"selectionDidChange" view:v]; }
@end

@interface FakeImeView : NSObject <MBImeView>
@property(nonatomic) BOOL imeActive;
@property(nonatomic) int32_t imeFieldSession;
@property(nonatomic) MBImeReset imeReset;
@property(nonatomic) NSUInteger imeSyncDepth;
@property(nonatomic) MBImeRevision imeRevision;
@property(nonatomic) BOOL kbShown;
@property(nonatomic) CGRect caretRect;
@property(nonatomic) NSRange marked;
@property(nonatomic, copy) NSString *doc;
@property(nonatomic) NSRange sel;
@property(nonatomic) BOOL isFirstResponder;
@property(nonatomic) BOOL deferResign;
@property(nonatomic) int becomeCalls;
@property(nonatomic) int resignCalls;
@property(nonatomic, strong) FakeImeDelegate *delegate;
@end

@implementation FakeImeView
- (instancetype)init {
  if (!(self = [super init])) return nil;
  _marked = NSMakeRange(NSNotFound, 0);
  _doc = @"";
  _sel = NSMakeRange(0, 0);
  _delegate = [FakeImeDelegate new];
  return self;
}
- (id<MBImeDelegate>)imeInputDelegate { return self.delegate; }
- (BOOL)becomeFirstResponder {
  self.becomeCalls++;
  if (!mb_ime_can_become_first_responder(self)) return NO;
  self.isFirstResponder = YES;
  return YES;
}
- (BOOL)resignFirstResponder {
  self.resignCalls++;
  if (self.deferResign) return NO;
  [self.delegate.events addObject:(self.marked.location == NSNotFound ? @"resignClean" : @"resignWithMarked")];
  self.isFirstResponder = NO;
  return YES;
}
@end

static FakeImeView *sent_field(void) {
  FakeImeView *v = [FakeImeView new];
  mb_ime_set(v, YES, CGRectZero, @"sent", 4, 4);
  mb_ime_let_go(v);
  mb_ime_set(v, YES, CGRectZero, @"", 0, 0);
  CHECK(v.imeRevision.clearedAtMs == nowMs && v.imeSyncDepth == 0);
  [v.delegate.events removeAllObjects];
  return v;
}

int main(void) {
  @autoreleasepool {
    FakeImeView *v = [FakeImeView new];
    NSArray *change = @[@"selectionWillChange", @"textWillChange", @"textDidChange", @"selectionDidChange"];

    // A third-party voice IME can revise committed text without ever marking it.
    {
      FakeImeView *s = [FakeImeView new];
      mb_ime_field_session(s, 1);
      mb_ime_set(s, YES, CGRectZero, @"sent", 4, 4);
      [s.delegate.events removeAllObjects];
      mb_ime_let_go(s);
      mb_ime_set(s, YES, CGRectZero, @"sent", 4, 4);
      CHECK([s.delegate.events isEqualToArray:change]);
      [s.delegate.events removeAllObjects];
      mb_ime_field_session(s, 2);
      mb_ime_set(s, YES, CGRectZero, @"sent", 4, 4);
      CHECK([s.delegate.events isEqualToArray:change]);
      [s.delegate.events removeAllObjects];
      mb_ime_field_session(s, 3);
      mb_ime_let_go(s);
      mb_ime_set(s, YES, CGRectZero, @"", 0, 0);
      CHECK([s.delegate.events isEqualToArray:change]);
      CHECK([s.delegate.before isEqualToString:@"sent"] && [s.delegate.after isEqualToString:@""]);
      CHECK(s.imeSyncDepth == 0);
      CHECK(!s.doc.length && NSEqualRanges(s.sel, NSMakeRange(0, 0)) && s.isFirstResponder);
      [s.delegate.events removeAllObjects];
      mb_ime_field_session(s, 3);
      mb_ime_set(s, YES, CGRectZero, @"", 0, 0);
      CHECK(s.delegate.events.count == 0);
    }

    // 0. The edit menu's Select (select:; its word is UIKit's tokenizer's: scripts/test-ios-edit-menu.sh): offered
    // only over a caret in words, nothing composed, not a secret's, the field focused; the word put in the keyboard's
    // copy with its delegate told.
    {
      FakeImeView *s = [FakeImeView new];
      CHECK(!mb_ime_can_select(s, NO));  // not focused
      mb_ime_set(s, YES, CGRectMake(0, 0, 2, 18), @"hello world", 11, 11);
      CHECK(mb_ime_can_select(s, NO));
      CHECK(!mb_ime_can_select(s, YES));  // a secret's
      s.sel = NSMakeRange(0, 5);
      CHECK(!mb_ime_can_select(s, NO));  // something picked
      s.sel = NSMakeRange(11, 0);
      s.marked = NSMakeRange(6, 5);
      CHECK(!mb_ime_can_select(s, NO));  // composing
      s.marked = NSMakeRange(NSNotFound, 0);
      [s.delegate.events removeAllObjects];
      mb_ime_put_sel(s, NSMakeRange(6, 5));
      CHECK(NSEqualRanges(s.sel, NSMakeRange(6, 5)));
      CHECK(([s.delegate.events isEqualToArray:@[@"selectionWillChange", @"selectionDidChange"]]));
      [s.delegate.events removeAllObjects];
      mb_ime_put_sel(s, NSMakeRange(6, 5));  // unchanged: nothing told
      CHECK(s.delegate.events.count == 0);
      CHECK([s.doc isEqualToString:@"hello world"]);
      mb_ime_set(s, YES, CGRectMake(0, 0, 2, 18), @"", 0, 0);
      CHECK(!mb_ime_can_select(s, NO));  // empty: paste alone
    }

    // 0b. What is composed ended by the person's hand on the field (editor.pion's commit_composing_by_hand): the host
    // told to let go first (hostapi ime_let_go), then the words and the pick: nothing marked left, the pick the
    // field's; told the pick alone, the marked words would stay the input method's to put its result over.
    {
      FakeImeView *s = [FakeImeView new];
      mb_ime_set(s, YES, CGRectZero, @"hello ", 6, 6);
      s.doc = @"hello ni";
      s.marked = NSMakeRange(6, 2);
      s.sel = NSMakeRange(8, 0);
      mb_ime_set(s, YES, CGRectZero, @"hello ni", 0, 5);
      CHECK(NSEqualRanges(s.marked, NSMakeRange(6, 2)) && NSEqualRanges(s.sel, NSMakeRange(8, 0)));
      [s.delegate.events removeAllObjects];
      mb_ime_let_go(s);
      mb_ime_set(s, YES, CGRectZero, @"hello ni", 0, 5);
      CHECK(s.marked.location == NSNotFound && NSEqualRanges(s.sel, NSMakeRange(0, 5)));
      NSArray *selection = @[@"selectionWillChange", @"selectionDidChange"];
      CHECK([s.delegate.events isEqualToArray:[change arrayByAddingObjectsFromArray:selection]]);
    }

    // 0c. The keys another field's while a word is composed (another session: ime_field_session): the view stays active
    // from the one to the other, so set_ime alone keeps the composition and the keyboard goes on with it in the next
    // field. The session told first, what was composed is let go of and the next field's words come.
    {
      FakeImeView *s = [FakeImeView new];
      mb_ime_field_session(s, 1);
      mb_ime_set(s, YES, CGRectZero, @"hello ", 6, 6);
      s.doc = @"hello ni";
      s.marked = NSMakeRange(6, 2);
      s.sel = NSMakeRange(8, 0);
      [s.delegate.events removeAllObjects];
      mb_ime_field_session(s, 1);  // told again as it is: kept
      CHECK(NSEqualRanges(s.marked, NSMakeRange(6, 2)) && s.delegate.events.count == 0);
      mb_ime_field_session(s, 2);
      CHECK(s.marked.location == NSNotFound);
      mb_ime_set(s, YES, CGRectZero, @"two", 3, 3);
      CHECK([s.doc isEqualToString:@"two"] && NSEqualRanges(s.sel, NSMakeRange(3, 0)));
      CHECK(s.marked.location == NSNotFound && s.isFirstResponder && s.becomeCalls == 1);
      CHECK([s.delegate.events isEqualToArray:[change arrayByAddingObjectsFromArray:change]]);
    }

    // 1. Idle view cannot become first responder (blocks UIKit modal/tab/window auto-restore).
    CHECK(!mb_ime_can_become_first_responder(v));
    CHECK(![v becomeFirstResponder]);
    CHECK(!v.isFirstResponder);

    // 2. Activating IME enables becoming first responder cleanly.
    mb_ime_set(v, YES, CGRectMake(10, 20, 2, 18), @"hello", 5, 5);
    CHECK(v.imeActive && v.isFirstResponder);
    CHECK(mb_ime_can_become_first_responder(v));
    CHECK([v.doc isEqualToString:@"hello"] && NSEqualRanges(v.sel, NSMakeRange(5, 0)));

    // 3. Ongoing Chinese Pinyin composition in the same focused field keeps marked text intact.
    v.doc = @"nihao";
    v.marked = NSMakeRange(0, 5);
    v.sel = NSMakeRange(5, 0);
    [v.delegate.events removeAllObjects];
    mb_ime_set(v, YES, CGRectMake(14, 20, 2, 18), @"nihao", 5, 5);
    CHECK(NSEqualRanges(v.marked, NSMakeRange(0, 5)));
    CHECK(v.delegate.events.count == 0);
    // While active, idle resign guard must be a no-op.
    mb_ime_resign_if_idle(v);
    CHECK(v.isFirstResponder);

    // 4. Leaving IME with open Pinyin marked text clears marked + notifies delegate before resigning.
    mb_ime_set(v, NO, CGRectZero, @"", 0, 0);
    CHECK(!v.imeActive && !v.isFirstResponder);
    CHECK(v.marked.location == NSNotFound);
    CHECK([v.doc isEqualToString:@""] && NSEqualRanges(v.sel, NSMakeRange(0, 0)));
    CHECK([v.delegate.events isEqualToArray:[change arrayByAddingObject:@"resignClean"]]);

    // 5. Wedged first responder (was == NO while isFirstResponder == YES) must still resign on mb_ime_set(NO).
    mb_ime_set(v, YES, CGRectMake(0, 0, 2, 18), @"a", 1, 1);
    v.deferResign = YES;
    mb_ime_set(v, NO, CGRectZero, @"", 0, 0);
    CHECK(!v.imeActive && v.isFirstResponder);
    v.deferResign = NO;
    int resignsBefore = v.resignCalls;
    mb_ime_set(v, NO, CGRectZero, @"", 0, 0);
    CHECK(v.resignCalls == resignsBefore + 1 && !v.isFirstResponder);

    // 6. Idle resign helper (called on keyboard show/frame/window key/app active/nav_put) clears any wedged responder.
    v.imeActive = NO;
    v.isFirstResponder = YES;
    v.doc = @"ni";
    v.marked = NSMakeRange(0, 2);
    v.sel = NSMakeRange(2, 0);
    [v.delegate.events removeAllObjects];
    mb_ime_resign_if_idle(v);
    CHECK(!v.isFirstResponder && v.marked.location == NSNotFound);
    CHECK([v.delegate.events isEqualToArray:[change arrayByAddingObject:@"resignClean"]]);

    // 7. A dictation into an empty field sent while its live result is still marked: the field's words (what is
    // composed left out) are "" before and after, so set_ime alone keeps the composition and the dictation puts its
    // settled result back in; the field's ime_let_go before it drops it and tells the keyboard the text changed.
    mb_ime_set(v, YES, CGRectMake(0, 0, 2, 18), @"", 0, 0);
    v.doc = @"\u80fd\u505a\u5230\u5417";
    v.marked = NSMakeRange(0, 4);
    v.sel = NSMakeRange(4, 0);
    [v.delegate.events removeAllObjects];
    mb_ime_set(v, YES, CGRectMake(0, 0, 2, 18), @"", 0, 0);
    CHECK(NSEqualRanges(v.marked, NSMakeRange(0, 4)) && v.delegate.events.count == 0);
    mb_ime_let_go(v);
    mb_ime_set(v, YES, CGRectMake(0, 0, 2, 18), @"", 0, 0);
    CHECK(v.marked.location == NSNotFound && v.isFirstResponder);
    CHECK([v.doc isEqualToString:@""] && NSEqualRanges(v.sel, NSMakeRange(0, 0)));
    CHECK([v.delegate.events isEqualToArray:[change arrayByAddingObjectsFromArray:change]]);
    CHECK(v.imeRevision.clearedAtMs == nowMs);
    mb_ime_set(v, NO, CGRectZero, @"", 0, 0);

    // 8. Out-of-bounds selection indices clamp cleanly.
    mb_ime_set(v, NO, CGRectZero, @"xy", -3, 999);
    CHECK(NSEqualRanges(v.sel, NSMakeRange(0, 2)));

    // 9. iPhone Mirroring / Continuity / hardware-keyboard focus: UIKit posts UIKeyboardWillHideNotification right on
    // becomeFirstResponder and reloadInputViews with CGRectZero or off-screen frames while no soft keyboard ever rose.
    // Focus MUST stay active (never send text_keyboard_gone).
    CGRect phoneRoot = CGRectMake(0, 0, 402, 874);
    CGFloat phoneSafeB = 34.0;
    CGRect softUp = CGRectMake(0, 546, 402, 328);
    CGRect softDown = CGRectMake(0, 874, 402, 270);
    mb_ime_set(v, YES, CGRectMake(16, 800, 2, 18), @"", 0, 0);
    CHECK(v.imeActive && v.isFirstResponder && !v.kbShown);
    CHECK(!mb_ime_should_blur_on_keyboard_hide(v, YES, NO, YES, NO, NO, CGRectZero, softDown, phoneRoot, phoneSafeB));
    CHECK(!mb_ime_should_blur_on_keyboard_hide(v, YES, NO, YES, NO, NO, softDown, CGRectMake(0, 874, 402, 0), phoneRoot, phoneSafeB));
    // Even if kbShown were somehow stale YES before suspension, an empty/off-screen begin frame clears kbShown and never blurs.
    v.kbShown = YES;
    CHECK(!mb_ime_should_blur_on_keyboard_hide(v, YES, NO, YES, NO, NO, CGRectZero, softDown, phoneRoot, phoneSafeB));
    CHECK(!v.kbShown);

    // 10. Continuity / hardware keyboard cancelling a rising soft keyboard mid-animation before DidShow settled kbShown,
    // or compact 55-69pt hardware-keyboard shortcut bar showing/hiding, must NOT blur.
    CHECK(!mb_ime_should_blur_on_keyboard_hide(v, YES, NO, YES, NO, NO, CGRectMake(0, 620, 402, 328), softDown, phoneRoot, phoneSafeB));
    CGRect barFrame = CGRectMake(0, 805, 402, 69);  // 69 - 34 = 35pt above safe area (< 120pt)
    CHECK(!mb_ime_frame_covers_foot(barFrame, phoneRoot, phoneSafeB));
    mb_ime_keyboard_settled(v, YES, barFrame, phoneRoot, phoneSafeB);
    CHECK(!v.kbShown);
    CHECK(!mb_ime_should_blur_on_keyboard_hide(v, YES, NO, YES, NO, NO, barFrame, softDown, phoneRoot, phoneSafeB));

    // 11. Non-local keyboard transitions (another app in Split View) or keyboards horizontally beside rootBounds are ignored.
    mb_ime_keyboard_settled(v, NO, softUp, phoneRoot, phoneSafeB);
    CHECK(!v.kbShown);
    mb_ime_keyboard_settled(v, YES, CGRectMake(-500, 546, 480, 328), phoneRoot, phoneSafeB);
    CHECK(!v.kbShown);

    // 12. Genuine user dismissal of a settled on-screen soft keyboard blurs once and clears kbShown; in-field updates
    // while active preserve kbShown.
    mb_ime_keyboard_settled(v, YES, softUp, phoneRoot, phoneSafeB);
    CHECK(v.kbShown);
    mb_ime_set(v, YES, CGRectMake(24, 500, 2, 18), @"a", 1, 1);
    CHECK(v.kbShown);
    // Non-local WillHide in Split View neither clears local kbShown nor blurs.
    CHECK(!mb_ime_should_blur_on_keyboard_hide(v, NO, NO, YES, NO, NO, softUp, softDown, phoneRoot, phoneSafeB));
    CHECK(v.kbShown);
    // Real local user dismissal off the bottom edge returns YES and clears kbShown (both height>0 and height==0 end rects).
    CHECK(mb_ime_should_blur_on_keyboard_hide(v, YES, NO, YES, NO, NO, softUp, softDown, phoneRoot, phoneSafeB));
    CHECK(!v.kbShown);
    CHECK(!mb_ime_should_blur_on_keyboard_hide(v, YES, NO, YES, NO, NO, softUp, softDown, phoneRoot, phoneSafeB));
    mb_ime_keyboard_settled(v, YES, softUp, phoneRoot, phoneSafeB);
    CHECK(mb_ime_should_blur_on_keyboard_hide(v, YES, NO, YES, NO, NO, softUp, CGRectMake(0, 874, 402, 0), phoneRoot, phoneSafeB));

    // 13. Hardware keyboard attached (hasHardwareKeyboard) or physical key press (mb_ime_hardware_key_active) before
    // UIKit hides the on-screen soft keyboard keeps focus.
    mb_ime_keyboard_settled(v, YES, softUp, phoneRoot, phoneSafeB);
    CHECK(!mb_ime_should_blur_on_keyboard_hide(v, YES, NO, YES, NO, YES, softUp, softDown, phoneRoot, phoneSafeB));
    CHECK(!v.kbShown);
    mb_ime_keyboard_settled(v, YES, softUp, phoneRoot, phoneSafeB);
    mb_ime_hardware_key_active(v);
    CHECK(!v.kbShown);
    CHECK(!mb_ime_should_blur_on_keyboard_hide(v, YES, NO, YES, NO, NO, softUp, softDown, phoneRoot, phoneSafeB));

    // 14. iPad docked keyboard pinched into floating mode, modal sheet presentation, backgrounding, or key catcher keep focus.
    CGRect padRoot = CGRectMake(0, 0, 1024, 1366);
    CGRect padSoftUp = CGRectMake(0, 1022, 1024, 344);
    CGRect padFloating = CGRectMake(220, 520, 320, 254);
    CGRect padSoftDown = CGRectMake(0, 1366, 1024, 344);
    mb_ime_keyboard_settled(v, YES, padSoftUp, padRoot, 20.0);
    CHECK(v.kbShown);
    CHECK(!mb_ime_should_blur_on_keyboard_hide(v, YES, NO, YES, NO, NO, padSoftUp, padFloating, padRoot, 20.0));
    CHECK(!v.kbShown);
    mb_ime_keyboard_settled(v, YES, padSoftUp, padRoot, 20.0);
    CHECK(!mb_ime_should_blur_on_keyboard_hide(v, YES, NO, YES, YES, NO, padSoftUp, padSoftDown, padRoot, 20.0));
    mb_ime_keyboard_settled(v, YES, padSoftUp, padRoot, 20.0);
    CHECK(!mb_ime_should_blur_on_keyboard_hide(v, YES, NO, NO, NO, NO, padSoftUp, padSoftDown, padRoot, 20.0));
    mb_ime_keyboard_settled(v, YES, padSoftUp, padRoot, 20.0);
    CHECK(!mb_ime_should_blur_on_keyboard_hide(v, YES, YES, YES, NO, NO, padSoftUp, padSoftDown, padRoot, 20.0));
    // Leaving IME clears kbShown.
    mb_ime_keyboard_settled(v, YES, padSoftUp, padRoot, 20.0);
    CHECK(v.kbShown);
    mb_ime_set(v, NO, CGRectZero, @"", 0, 0);
    CHECK(!v.kbShown);

    // 15. iOS cold-launch theme_pref selection mirrors Android ThemePrefs (invar.theme_pref -> legacy mbui.theme_pref).
    CHECK([MB_THEME_PREF_KEY isEqualToString:@"invar.theme_pref"]);
    CHECK([MB_THEME_PREF_LEGACY_KEY isEqualToString:@"mbui.theme_pref"]);
    CHECK([mb_ios_theme_pref_pick(nil, nil) isEqualToString:@"system"]);
    CHECK([mb_ios_theme_pref_pick(nil, @"dark") isEqualToString:@"dark"]);
    CHECK([mb_ios_theme_pref_pick(nil, @"light") isEqualToString:@"light"]);
    CHECK([mb_ios_theme_pref_pick(@"light", @"dark") isEqualToString:@"light"]);
    CHECK([mb_ios_theme_pref_pick(@"system", @"dark") isEqualToString:@"system"]);
    CHECK([mb_ios_theme_pref_pick(@"sepia", @"dark") isEqualToString:@"system"]);
    CHECK([mb_ios_theme_pref_pick(nil, @"sepia") isEqualToString:@"system"]);

    // 16. Runtime system dark-mode sync follows live trait changes until explicit hostapi::set_dark override.
    CHECK(mb_ios_effective_dark(-1, @"system", YES) == YES);
    CHECK(mb_ios_effective_dark(-1, @"system", NO) == NO);
    CHECK(mb_ios_effective_dark(-1, @"dark", NO) == YES);
    CHECK(mb_ios_effective_dark(-1, @"light", YES) == NO);
    CHECK(mb_ios_effective_dark(0, @"dark", YES) == NO);
    CHECK(mb_ios_effective_dark(0, @"system", YES) == NO);
    CHECK(mb_ios_effective_dark(1, @"light", NO) == YES);
    CHECK(mb_ios_effective_dark(1, @"system", NO) == YES);

    // 17. Soft-keyboard inset (`mb_ime_over_pt`): edge-to-edge measures from the window bottom (no safeBottom
    // subtraction across portrait and landscape), while non-edge preserves safeBottom subtraction.
    CHECK(mb_ime_over_pt(1, 874.0, 34.0, 546.0, -1.0) == 328.0);
    CHECK(mb_ime_over_pt(1, 874.0, 0.0, 546.0, -1.0) == 328.0);
    // Mid-animation keyboard rising through the bottom 34pt safe area is reported immediately in edge mode.
    CHECK(mb_ime_over_pt(1, 874.0, 34.0, 854.0, -1.0) == 20.0);
    // Stale guide mark guarded by kb_said_y (takes MIN(kb_said_y, topY)).
    CHECK(mb_ime_over_pt(1, 678.0, 34.0, 678.0, 358.0) == 320.0);
    CHECK(mb_ime_over_pt(1, 678.0, 34.0, 340.0, 358.0) == 338.0);
    // Clamped to 0 when dismissed or below window bottom, or when rootHeight <= 0.
    CHECK(mb_ime_over_pt(1, 874.0, 34.0, 874.0, -1.0) == 0.0);
    CHECK(mb_ime_over_pt(1, 874.0, 34.0, 900.0, -1.0) == 0.0);
    CHECK(mb_ime_over_pt(1, 0.0, 34.0, 0.0, -1.0) == 0.0);
    // Non-edge mode continues subtracting safeBottom from rootHeight - topY and clamps to 0.
    CHECK(mb_ime_over_pt(0, 874.0, 34.0, 546.0, -1.0) == 294.0);
    CHECK(mb_ime_over_pt(0, 874.0, 34.0, 850.0, -1.0) == 0.0);
    CHECK(mb_ime_over_pt(0, 874.0, 34.0, 840.0, -1.0) == 0.0);

    // 18. The keyboard's top followed through its motion (`mb_ime_top_pt`). The screen turned upright with the keyboard
    // up, as iOS 27.0 moves the mark: at rest on the side, sent away with the screen, then up to the keyboard's new
    // height while it is still shown moving by the first two. No higher than it was on the side.
    double highest = 0.0;
    CHECK(mb_ime_top_pt(178.0, 178.0, NO, &highest) == 178.0);
    CHECK(mb_ime_top_pt(184.7, 874.0, YES, &highest) == 184.7);
    CHECK(mb_ime_top_pt(-99.1, 580.0, YES, &highest) == 178.0);
    CHECK(mb_ime_top_pt(165.4, 580.0, YES, &highest) == 178.0);
    CHECK(mb_ime_top_pt(231.5, 580.0, YES, &highest) == 231.5);
    CHECK(mb_ime_top_pt(580.0, 580.0, NO, &highest) == 580.0);
    // Where it was before it last rested no longer counts.
    CHECK(mb_ime_top_pt(400.0, 874.0, YES, &highest) == 580.0);
    CHECK(mb_ime_top_pt(874.0, 874.0, NO, &highest) == 874.0);
    // Up, turned back on the way, and down: where the system draws it.
    CHECK(mb_ime_top_pt(874.0, 546.0, YES, &highest) == 874.0);
    CHECK(mb_ime_top_pt(700.0, 546.0, YES, &highest) == 700.0);
    CHECK(mb_ime_top_pt(650.0, 874.0, YES, &highest) == 650.0);
    CHECK(mb_ime_top_pt(800.0, 874.0, YES, &highest) == 800.0);
    // Higher while it is up (a taller keyboard).
    CHECK(mb_ime_top_pt(546.0, 546.0, NO, &highest) == 546.0);
    CHECK(mb_ime_top_pt(520.0, 500.0, YES, &highest) == 520.0);
    CHECK(mb_ime_top_pt(500.0, 500.0, YES, &highest) == 500.0);
    // Made lower or higher at once, not animated: there, though still shown where it was.
    CHECK(mb_ime_top_pt(500.0, 834.0, NO, &highest) == 834.0);
    CHECK(mb_ime_top_pt(834.0, 562.0, NO, &highest) == 562.0);

    // 19. Replacement offsets are UTF-16 positions in the current document. Even a zero-length insertion
    // has to name an existing position. A missing range does not mean (0, 0).
    CHECK(!mb_ime_valid_range(NO, 0, 0, 0));
    CHECK(!mb_ime_valid_range(YES, -1, 0, 4));
    CHECK(!mb_ime_valid_range(YES, 3, 2, 4));
    CHECK(!mb_ime_valid_range(YES, 0, 4, 0));
    CHECK(!mb_ime_valid_range(YES, 5, 5, 4));
    CHECK(mb_ime_valid_range(YES, 0, 0, 0));
    CHECK(mb_ime_valid_range(YES, 2, 4, 4));
    CHECK(mb_ime_valid_range(YES, 4, 4, 4));

    // 19b. A keyboard can use replaceRange:withText: at (0, 0) for the write after an empty delete.
    // The range is valid. Only the late nonempty replacement should be discarded and resynchronized.
    {
      FakeImeView *s = sent_field();
      mb_ime_note_delete(s, NO, nowMs + 20);
      CHECK(mb_ime_valid_range(YES, 0, 0, s.doc.length));
      CHECK(mb_ime_drop_revision(s, @"revised", NO, nowMs + 119));
      CHECK(!s.doc.length && NSEqualRanges(s.sel, NSMakeRange(0, 0)) && [s.delegate.events isEqualToArray:change]);
      s = sent_field();
      CHECK(!mb_ime_drop_revision(s, @"new", NO, nowMs + 1));
      CHECK(!s.delegate.events.count);
      s = sent_field();
      mb_ime_note_delete(s, NO, nowMs + 1);
      CHECK(!mb_ime_drop_revision(s, @"", NO, nowMs + 2));
      CHECK(!s.delegate.events.count);
    }

    // 20. Two steps: commit_composing syncs the full sentence, then the app sets the field to empty.
    // A burst of empty deletes and a revision is one write to discard, not a ban on the next input.
    {
      FakeImeView *s = [FakeImeView new];
      mb_ime_field_session(s, 1);
      mb_ime_set(s, YES, CGRectZero, @"", 0, 0);
      s.doc = @"spoken";
      s.marked = NSMakeRange(0, 6);
      s.sel = NSMakeRange(6, 0);
      [s.delegate.events removeAllObjects];
      mb_ime_field_session(s, 2);
      mb_ime_let_go(s);
      mb_ime_set(s, YES, CGRectZero, @"spoken", 6, 6);
      CHECK([s.delegate.events isEqualToArray:change]);
      CHECK(s.marked.location == NSNotFound && !s.imeRevision.clearedAtMs);
      mb_ime_field_session(s, 3);
      mb_ime_set(s, YES, CGRectZero, @"", 0, 0);
      CHECK(s.imeRevision.clearedAtMs == nowMs);
      [s.delegate.events removeAllObjects];
      mb_ime_note_delete(s, NO, nowMs + 20);
      mb_ime_note_delete(s, NO, nowMs + 90);
      CHECK(mb_ime_drop_revision(s, @"revised", NO, nowMs + 130));
      CHECK(!s.doc.length && !s.imeSyncDepth && [s.delegate.events isEqualToArray:change]);
      CHECK(!mb_ime_drop_revision(s, @"new", NO, nowMs + 131));
      CHECK(!s.imeRevision.clearedAtMs && !s.imeRevision.staleDeleteAtMs);
    }

    // 21. Both limits are inclusive. Repeating the same empty document does not restart the clock.
    {
      MBImeRevision initial = {MB_IME_CLEARED, 0, 0};
      MBImeRevision deleted = mb_ime_revision(initial, YES, 0);
      CHECK(mb_ime_revision(deleted, NO, 0).stage == MB_IME_DISCARD);
      CHECK(mb_ime_revision(deleted, NO, -1).stage == MB_IME_IDLE);
      FakeImeView *s = sent_field();
      mb_ime_note_delete(s, NO, nowMs + 600);
      CHECK(mb_ime_drop_revision(s, @"marked", NO, nowMs + 700));
      CHECK([s.delegate.events isEqualToArray:change]);
      s = sent_field();
      mb_ime_note_delete(s, NO, nowMs + 10);
      CHECK(!mb_ime_drop_revision(s, @"a", NO, nowMs + 111));
      s = sent_field();
      nowMs += 400;
      mb_ime_set(s, YES, CGRectZero, @"", 0, 0);
      mb_ime_note_delete(s, NO, nowMs + 201);
      CHECK(!mb_ime_drop_revision(s, @"a", NO, nowMs + 202));
    }

    // 22. No empty delete: ordinary typing, preedit and a new dictation all start immediately.
    for (NSString *text in @[@"a", @"ni", @"another sentence"]) {
      FakeImeView *s = sent_field();
      CHECK(!mb_ime_drop_revision(s, text, NO, nowMs + 1));
      CHECK(!s.imeRevision.clearedAtMs && !s.imeRevision.staleDeleteAtMs && !s.delegate.events.count);
    }
    {
      FakeImeView *s = sent_field();
      mb_ime_note_delete(s, NO, nowMs + 1);
      CHECK(!mb_ime_drop_revision(s, @"a", NO, nowMs + 251));
      s = sent_field();
      mb_ime_note_delete(s, YES, nowMs + 1);  // a key catcher's Backspace
      CHECK(!mb_ime_drop_revision(s, @"a", NO, nowMs + 2));
      s = sent_field();
      mb_ime_note_delete(s, NO, nowMs + 1);
      mb_ime_forget_revision(s);  // paste: delivers the clipboard directly, bypassing keyboard revisions
      CHECK(!mb_ime_drop_revision(s, @"a", NO, nowMs + 2));
      s = sent_field();
      mb_ime_note_delete(s, NO, nowMs + 1);
      mb_ime_set(s, NO, CGRectZero, @"", 0, 0);
      mb_ime_set(s, YES, CGRectZero, @"", 0, 0);
      CHECK(!mb_ime_drop_revision(s, @"a", NO, nowMs + 2));
      s = [FakeImeView new];
      mb_ime_set(s, YES, CGRectZero, @"", 0, 0);
      mb_ime_let_go(s);
      mb_ime_set(s, YES, CGRectZero, @"", 0, 0);  // already empty
      mb_ime_note_delete(s, NO, nowMs + 1);
      CHECK(!mb_ime_drop_revision(s, @"a", NO, nowMs + 2));
    }

    // 23. A standalone reset must reach a focused keyboard even without a mark or a following set_ime.
    // Check after the queued resets, with no timer. An idle view or one that yielded focus stays quiet.
    FakeImeView *letGo = [FakeImeView new], *session = [FakeImeView new], *idle = [FakeImeView new];
    mb_ime_set(letGo, YES, CGRectZero, @"", 0, 0);
    mb_ime_set(session, YES, CGRectZero, @"word", 4, 4);
    [session.delegate.events removeAllObjects];
    mb_ime_let_go(letGo);
    mb_ime_field_session(session, 1);
    mb_ime_let_go(idle);
    FakeImeView *away = sent_field();
    mb_ime_let_go(away);
    away.isFirstResponder = NO;
    FakeImeView *typing = sent_field();
    mb_ime_let_go(typing);
    CHECK(mb_ime_begin_input(typing) && [typing.delegate.events isEqualToArray:change]);
    CHECK(!mb_ime_drop_revision(typing, @"ni", NO, nowMs + 1));
    typing.doc = @"ni";
    typing.marked = NSMakeRange(0, 2);
    dispatch_async(dispatch_get_main_queue(), ^{
      CHECK([letGo.delegate.events isEqualToArray:change]);
      CHECK([session.delegate.events isEqualToArray:change]);
      CHECK(!letGo.imeSyncDepth && !session.imeSyncDepth);
      CHECK(!idle.delegate.events.count && !away.delegate.events.count);
      CHECK([typing.delegate.events isEqualToArray:change] && typing.marked.length == 2);
      // A delayed clear still belongs to the reset. Another turn's standalone let_go is a new request.
      mb_ime_set(session, YES, CGRectZero, @"", 0, 0);
      CHECK(session.imeRevision.clearedAtMs == nowMs);
      [letGo.delegate.events removeAllObjects];
      mb_ime_let_go(letGo);
      mb_ime_let_go(letGo);
      dispatch_async(dispatch_get_main_queue(), ^{
        CHECK([letGo.delegate.events isEqualToArray:change]);
        if (!failed) printf("ios_ime: ok (%d checks)\n", checks);
        exit(failed);
      });
    });
  }
  dispatch_main();
}
