// The iOS host's field edit menu, end to end on a simulator (scripts/test-ios-edit-menu.sh): the real host
// (libinvar_host_ios.a: MBView, its UITextInput, its UIEditMenuInteraction) driven as the app's field would drive it
// (mb_host_ime_action, mb_host_set_ime, mb_host_text_menu, from a stand-in app's frames), the keyboard each kind of
// field asks for, the system's edit actions
// sent to the first responder as the menu sends them (select:, selectAll:, copy:, paste:), and what the host told
// the app back (its text and key callbacks) checked: the menu presented with the system's suggested actions, the word
// UIKit's own tokenizer picks for Select (adjacent words, the end, spaces, CJK, emoji, combining marks), nothing for
// Select while composing or in a secret, the pasteboard's words pasted; and where the view hands each touch on by its
// own type (an iPad's pointer's as a mouse's, said so by event_finger; a finger's as a finger's; both in one batch, a
// move's coalesced samples, called off). No screenshot: the lines it prints are the evidence, `EDITMENU PASS` last as
// it exits 0 (simctl does not pass its exit code on: scripts/test-ios-edit-menu.sh).
#import <UIKit/UIKit.h>
#import <UIKit/UIGestureRecognizerSubclass.h>
#import <objc/runtime.h>
#include <stdio.h>
#include "apple.h"
#include "moonbit.h"

void mb_host_run(moonbit_string_t title, mb_frame_fn frame, mb_pointer_fn pointer, mb_wheel_fn wheel, mb_key_fn key,
                 mb_text_fn text);
void mb_host_set_ime(int32_t active, double x, double y, double w, double h, moonbit_string_t text, int32_t a,
                     int32_t b);
void mb_host_text_menu(int32_t shown, double x, double y, double w, double h, int32_t can);
void mb_host_ime_action(int32_t kind);
void mb_host_ime_let_go(void);
BOOL mb_ios_pasteboard_probe_status(uint64_t *outSeq, BOOL *outProbed, BOOL *outStale);
void mb_host_clipboard_set_html(moonbit_string_t text, moonbit_string_t html);
int32_t mb_host_clip_read(void);
int32_t mb_host_clip_state(int32_t id);
moonbit_string_t mb_host_clip_text(int32_t id);
moonbit_string_t mb_host_clip_html(int32_t id);
void mb_host_clip_end(int32_t id);

double mb_host_event_time(void);
int32_t mb_host_view_open(int32_t kind, moonbit_string_t arg);
void mb_host_view_tell(int32_t vid, int32_t what, moonbit_string_t text);
void mb_host_view_place(int32_t vid, double x, double y, double w, double h, double cx0, double cy0, double cx1,
                        double cy1, double r0, double r1, double r2, double r3, int32_t shown);
void mb_host_view_close(int32_t vid);

@interface MBTakeTouch : UIGestureRecognizer <UIGestureRecognizerDelegate>
@property(nonatomic, weak) UIView *canvas;
- (void)canvasTouch:(int)kind of:(UITouch *)u at:(CGPoint)p time:(double)t;
@end
void mb_host_request_frame(void);
void mb_host_exit(int32_t code);
int32_t mb_host_event_finger(void);
int32_t mb_host_event_stylus(double *out, int32_t len);

static int failed;
static int step;
static int wait_until;
static NSMutableArray<NSString *> *told;       // what the host told the app (text and key callbacks), in order
static NSMutableArray<NSString *> *suggested;  // the system's suggested actions as the menu was asked for, in order
static int menus_asked;
static int32_t html_read;  // the clipboard's read under way

#define CHECK(c, ...)                                                    \
  do {                                                                   \
    if (!(c)) {                                                          \
      fprintf(stderr, "EDITMENU FAIL %s:%d: %s: ", __FILE__, __LINE__, #c); \
      fprintf(stderr, __VA_ARGS__);                                      \
      fprintf(stderr, "\n");                                             \
      failed = 1;                                                        \
    }                                                                    \
  } while (0)

static moonbit_string_t mstr(NSString *s) {
  moonbit_string_t m = moonbit_make_string_raw((int32_t)s.length);
  [s getCharacters:(unichar *)m range:NSMakeRange(0, s.length)];
  return m;
}

static NSString *nstr(moonbit_string_t s) { return mb_ns_from_string(s) ?: @""; }

static void on_text(int32_t wid, int32_t kind, moonbit_string_t s, int32_t a, int32_t b) {
  (void)wid;
  [told addObject:[NSString stringWithFormat:@"text %d '%@' %d %d", kind, nstr(s), a, b]];
}
static void on_key(int32_t wid, int32_t code, int32_t mods) {
  (void)wid;
  [told addObject:[NSString stringWithFormat:@"key %d %d", code, mods]];
}
static NSMutableArray<NSString *> *pointed;  // the pointer's events the host handed on: kind x y id/button by
static double point_times[8];
static int point_ids[8], point_kinds[8];
static double point_pens[8][7], point_x[8];
static int point_slots[8];
static void on_pointer(int32_t wid, int32_t k, double x, double y, int32_t id) {
  (void)wid;
  if (pointed.count < 8) {
    point_times[pointed.count] = mb_host_event_time();
    point_ids[pointed.count] = id;
    point_kinds[pointed.count] = k;
    point_x[pointed.count] = x;
    point_slots[pointed.count] = mb_host_event_stylus(point_pens[pointed.count], 7);
    double short_read[7] = {-1};
    CHECK(mb_host_event_stylus(short_read, 6) == 0 && short_read[0] == -1, "no short pen read");
  }
  [pointed addObject:[NSString stringWithFormat:@"%d %.0f %.0f %d %d", k, x, y, id, mb_host_event_finger()]];
}
static void on_wheel(int32_t wid, double a, double b, double c, double d, int32_t e) { (void)wid, (void)a, (void)b, (void)c, (void)d, (void)e; }

// A touch as UIKit hands it to the view, made here: its type (a finger's, UITouchTypeDirect, or an iPad's pointer's,
// UITouchTypeIndirectPointer), where it is and when, read by the host as a real one's are.
@interface FakeTouch : UITouch
@property(nonatomic) UITouchType fakeType;
@property(nonatomic) CGPoint at;
@property(nonatomic) NSTimeInterval stamp;
@property(nonatomic) UITouchPhase fakePhase;
@property(nonatomic) CGFloat pressure, maximum, altitude, azimuth;
@property(nonatomic) UITouchProperties pending;
@end
@implementation FakeTouch
- (UITouchType)type { return self.fakeType; }
- (UITouchPhase)phase { return self.fakePhase; }
- (NSTimeInterval)timestamp { return self.stamp; }
- (CGPoint)locationInView:(UIView *)v { return self.at; }
- (CGPoint)preciseLocationInView:(UIView *)v { return CGPointMake(self.at.x + .25, self.at.y); }
- (CGFloat)force { return self.pressure; }
- (CGFloat)maximumPossibleForce { return self.maximum; }
- (CGFloat)altitudeAngle { return self.altitude; }
- (CGFloat)azimuthAngleInView:(UIView *)v { return self.azimuth; }
- (UITouchProperties)estimatedPropertiesExpectingUpdates { return self.pending; }
@end
static FakeTouch *fake_touch(UITouchType type, double x, double y, double stamp) {
  FakeTouch *u = [FakeTouch new];
  u.fakeType = type;
  u.at = CGPointMake(x, y);
  u.stamp = stamp;
  return u;
}
// The event they come with: its touches, its buttons held, each touch's samples coalesced into it.
@interface FakeEvent : UIEvent
@property(nonatomic, copy) NSSet<UITouch *> *touches;
@property(nonatomic) UIEventButtonMask buttons;
@property(nonatomic, strong) NSMapTable<UITouch *, NSArray<UITouch *> *> *coalesced;
@end
@implementation FakeEvent
- (NSSet<UITouch *> *)allTouches { return self.touches; }
- (UIEventButtonMask)buttonMask { return self.buttons; }
- (NSArray<UITouch *> *)coalescedTouchesForTouch:(UITouch *)u { return [self.coalesced objectForKey:u]; }
@end
static FakeEvent *fake_event(NSSet<UITouch *> *all, UIEventButtonMask buttons) {
  FakeEvent *e = [FakeEvent new];
  e.touches = all;
  e.buttons = buttons;
  e.coalesced = [NSMapTable strongToStrongObjectsMapTable];
  return e;
}
// What the host handed on of `touches` (one callback's, `phase` began, moved, ended or cancelled), as one line.
static NSString *sent(UIView *v, int phase, NSSet<UITouch *> *touches, FakeEvent *e) {
  [pointed removeAllObjects];
  if (phase == 0) [v touchesBegan:touches withEvent:e];
  if (phase == 1) [v touchesMoved:touches withEvent:e];
  if (phase == 2) [v touchesEnded:touches withEvent:e];
  if (phase == 3) [v touchesCancelled:touches withEvent:e];
  CHECK(mb_host_event_finger() == -1, "event_finger put back after the callback");
  double out[7];
  CHECK(mb_host_event_stylus(out, 7) == 0, "no stylus outside a pointer callback");
  return [pointed componentsJoinedByString:@" | "];
}

static void stylus_input(UIView *v) {
  double t = CACurrentMediaTime() - .04;
  FakeTouch *p = fake_touch(UITouchTypePencil, 20, 30, t);
  FakeTouch *f = fake_touch(UITouchTypeDirect, 10, 15, t + .001);
  p.pressure = 1;
  p.maximum = 4;
  p.pending = UITouchPropertyForce;
  NSSet *both = [NSSet setWithObjects:p, f, nil];
  FakeEvent *event = fake_event(both, 0);
  sent(v, 0, both, event);
  CHECK(pointed.count == 2 && point_slots[0] == 7 && point_slots[1] == 0 && point_pens[0][0] == 1 &&
        point_x[0] == 20.25 && point_x[1] == 10 && point_pens[0][5] == 1, "precise Pencil down and direct finger");
  int pen = point_ids[0], finger = point_ids[1];
  FakeTouch *h = fake_touch(UITouchTypePencil, 21, 31, t + .005);
  h.pressure = 2;
  h.maximum = 5;
  h.altitude = .625;
  h.azimuth = 4;
  h.pending = UITouchPropertyAltitude | UITouchPropertyAzimuth;
  f.stamp = t + .006;
  p.stamp = t + .009;
  p.pressure = 3;
  p.pending = 0;
  p.azimuth = .5;
  [event.coalesced setObject:@[ h, p ] forKey:p];
  sent(v, 1, both, event);
  CHECK(pointed.count == 3 && point_kinds[0] == 14 && point_kinds[1] == 14 && point_kinds[2] == 11 &&
        point_ids[0] == pen && point_ids[1] == finger && point_ids[2] == pen && point_slots[0] == 7 &&
        point_slots[1] == 0 && point_slots[2] == 7, "coalesced pencil, finger, pencil exactly once");
  CHECK(point_x[0] == 21.25 && point_pens[0][1] == 2 && point_pens[0][2] == 5 && point_pens[0][3] == .625 &&
        point_pens[0][4] == 4 && point_pens[0][5] == h.pending && point_pens[0][6] == 3 &&
        point_pens[2][1] == 3 && point_pens[2][2] == 4 && point_pens[2][4] == .5 && !point_pens[2][5] &&
        fabs(point_times[2] - point_times[0] - 4) < .01, "each point owns its axes, estimates and time");
  p.pressure = 0;
  sent(v, 2, both, event);
  CHECK(pointed.count == 2 && !point_slots[0] && point_slots[1] == 7 && !point_pens[1][1], "zero force on lift");
  p.maximum = 0;
  p.pressure = 1;
  sent(v, 0, both, event);
  CHECK(point_slots[1] == 7 && point_pens[1][1] == 1 && !point_pens[1][2] && point_pens[1][6] == 3,
        "Pencil without pressure range has no relative pressure");
  f.stamp = t + .011;
  p.stamp = t + .012;
  double before = mb_now_ms();
  sent(v, 3, both, event);
  double after = mb_now_ms();
  CHECK(pointed.count == 2 && !point_slots[0] && !point_slots[1] && point_times[0] >= before &&
        point_times[1] >= point_times[0] && point_times[1] <= after, "cancel is dated now and carries no pen sample");
  fprintf(stderr, "EDITMENU stylus down/history/finger/tail/up, missing pressure and cancellation checked\n");
}

static UIView<UITextInput> *field_view(void) {
  for (UIScene *sc in UIApplication.sharedApplication.connectedScenes) {
    if (![sc isKindOfClass:UIWindowScene.class]) continue;
    for (UIWindow *w in ((UIWindowScene *)sc).windows) {
      NSMutableArray<UIView *> *q = [NSMutableArray arrayWithObject:w];
      while (q.count) {
        UIView *v = q.firstObject;
        [q removeObjectAtIndex:0];
        if ([v conformsToProtocol:@protocol(UITextInput)]) return (UIView<UITextInput> *)v;
        [q addObjectsFromArray:v.subviews];
      }
    }
  }
  return nil;
}

static NSRange sel_of(UIView *v) { return [[v valueForKey:@"sel"] rangeValue]; }

// The field focused with `text`, the caret at `caret`, as the app's field says it each frame (ime action `kind`).
static void field_says(NSString *text, int caret, int kind) {
  mb_host_ime_action(kind);
  mb_host_set_ime(1, 20, 120, 2, 22, mstr(text), caret, caret);
}

// Select sent at a caret at `caret` in `text`: the range the host told the app (text kind 15), {NSNotFound, 0} none.
static NSRange select_at(UIView<UITextInput> *v, NSString *text, int caret) {
  field_says(text, caret, 0);
  [told removeAllObjects];
  BOOL can = [v canPerformAction:@selector(select:) withSender:nil];
  [UIApplication.sharedApplication sendAction:@selector(select:) to:nil from:nil forEvent:nil];
  NSRange r = NSMakeRange(NSNotFound, 0);
  for (NSString *t in told) {
    int a, b;
    if (sscanf(t.UTF8String, "text 15 '' %d %d", &a, &b) == 2) r = NSMakeRange(a, b - a);
  }
  CHECK(can == (r.location != NSNotFound), "canPerformAction select: %d vs picked %lu in '%s' at %d", can,
        (unsigned long)r.location, text.UTF8String, caret);
  if (r.location != NSNotFound) {
    CHECK(NSEqualRanges(sel_of(v), r), "the keyboard's copy picks what the field was told");
    // (never inside a character: a surrogate pair or a letter and its marks whole)
    NSRange ca = [text rangeOfComposedCharacterSequenceAtIndex:r.location];
    CHECK(ca.location == r.location, "word starts inside a character in '%s'", text.UTF8String);
    if (NSMaxRange(r) < text.length) {
      NSRange cb = [text rangeOfComposedCharacterSequenceAtIndex:NSMaxRange(r)];
      CHECK(cb.location == NSMaxRange(r), "word ends inside a character in '%s'", text.UTF8String);
    }
  }
  fprintf(stderr, "EDITMENU select '%s' at %d -> %s\n", text.UTF8String, caret,
          r.location == NSNotFound ? "none" : [[text substringWithRange:r] UTF8String]);
  return r;
}

static void expect_word(UIView<UITextInput> *v, NSString *text, int caret, NSString *want) {
  NSRange r = select_at(v, text, caret);
  NSString *got = r.location == NSNotFound ? nil : [text substringWithRange:r];
  CHECK((want == nil && got == nil) || [got isEqualToString:want], "'%s' at %d: want '%s', got '%s'", text.UTF8String,
        caret, want ? want.UTF8String : "(none)", got ? got.UTF8String : "(none)");
}

static void finish(void) {
  fprintf(stderr, failed ? "EDITMENU FAILED\n" : "EDITMENU PASS\n");
  mb_host_exit(failed ? 1 : 0);
}

static MBTakeTouch *installed_page_recognizer(void) {
  UIView *under = mb_views_root(CGRectZero);
  for (UIGestureRecognizer *g in under.gestureRecognizers)
    if ([g isKindOfClass:MBTakeTouch.class]) return (MBTakeTouch *)g;
  return nil;
}

static MBTakeTouch *page_recognizer(UIView *v) {
  MBTakeTouch *take = [[MBTakeTouch alloc] initWithTarget:nil action:nil];
  UIView *under = mb_views_root(CGRectZero);
  take.canvas = v;
  take.allowedTouchTypes = installed_page_recognizer().allowedTouchTypes;
  take.delegate = take;
  take.cancelsTouchesInView = YES;
  take.delaysTouchesBegan = NO;
  take.delaysTouchesEnded = NO;
  [under addGestureRecognizer:take];
  CHECK(under.window && take.view == under, "recognizer attached to the page root");
  return take;
}

// UIKit filters touches before it calls touchesBegan:. Check the recognizer installed by the host itself,
// then drive the page callbacks explicitly (the simulator has no physical Pencil).
static void page_input(UIView *v, int vid) {
  MBTakeTouch *installed = installed_page_recognizer();
  NSArray<NSNumber *> *types = installed.allowedTouchTypes;
  fprintf(stderr, "EDITMENU page allows direct=%d pencil=%d pointer=%d\n",
          [types containsObject:@(UITouchTypeDirect)], [types containsObject:@(UITouchTypePencil)],
          [types containsObject:@(UITouchTypeIndirectPointer)]);
  CHECK(installed && [types containsObject:@(UITouchTypeDirect)] && [types containsObject:@(UITouchTypePencil)] &&
        ![types containsObject:@(UITouchTypeIndirectPointer)], "page must accept a finger and Pencil, not a pointer");
  mb_host_view_tell(vid, 2, mstr(@"vertical 8"));
  enum { Pencil, SecondUp, SecondCancelled };
  const char *cases[] = {"Pencil callback", "second up", "second cancelled"};
  for (int i = Pencil; i <= SecondCancelled; ++i) {
    MBTakeTouch *take = page_recognizer(v);
    double t = CACurrentMediaTime();
    FakeTouch *first = fake_touch(i == Pencil ? UITouchTypePencil : UITouchTypeDirect, 100, 120, t);
    first.pressure = .25;
    NSSet *one = [NSSet setWithObject:first];
    FakeEvent *e = fake_event(one, 0);
    [pointed removeAllObjects];
    [take touchesBegan:one withEvent:e];
    // Keep it alive through takeover so a stale weak reference would still emit a second down.
    __attribute__((objc_precise_lifetime)) FakeTouch *second = nil;
    if (i != Pencil) {
      second = fake_touch(UITouchTypeDirect, 160, 120, t);
      NSSet *two = [NSSet setWithObject:second];
      FakeEvent *both = fake_event([one setByAddingObject:second], 0);
      [take touchesBegan:two withEvent:both];
      second.fakePhase = i == SecondUp ? UITouchPhaseEnded : UITouchPhaseCancelled;
      if (i == SecondUp) [take touchesEnded:two withEvent:both];
      else [take touchesCancelled:two withEvent:both];
    }
    CHECK(!pointed.count, "nothing sent until vertical takeover");
    first.pressure = .75;
    first.at = CGPointMake(100, 165);
    first.fakePhase = UITouchPhaseMoved;
    [take touchesMoved:one withEvent:e];
    first.fakePhase = UITouchPhaseEnded;
    [take touchesEnded:one withEvent:e];
    fprintf(stderr, "EDITMENU page %s [%s]\n", cases[i], [pointed componentsJoinedByString:@" | "].UTF8String);
    CHECK(pointed.count == 3 && point_kinds[0] == 10 && point_kinds[1] == 11 && point_kinds[2] == 12 &&
          point_ids[0] == point_ids[1] && point_ids[1] == point_ids[2],
          "first page contact should complete, %s", cases[i]);
    if (i == Pencil) CHECK(point_pens[0][1] == .25 && point_pens[1][1] == .75, "delayed down keeps original force");
    [take.view removeGestureRecognizer:take];
  }
  // The second contact's UITouch has also changed by the time the page lets go.
  MBTakeTouch *take = page_recognizer(v);
  double t = CACurrentMediaTime() - .05;
  FakeTouch *f = fake_touch(UITouchTypeDirect, 100, 120, t);
  FakeTouch *p = fake_touch(UITouchTypePencil, 145, 120, t + .001);
  p.pressure = .25;
  NSSet *both = [NSSet setWithObjects:f, p, nil];
  FakeEvent *e = fake_event(both, 0);
  [pointed removeAllObjects];
  [take touchesBegan:[NSSet setWithObject:f] withEvent:e];
  [take touchesBegan:[NSSet setWithObject:p] withEvent:e];
  FakeTouch *h = fake_touch(UITouchTypePencil, 146, 120, t + .002);
  h.pressure = .5;
  p.pressure = .75;
  p.at = CGPointMake(147, 120);
  p.stamp = t + .004;
  f.at = CGPointMake(100, 165);
  f.stamp = t + .003;
  f.fakePhase = p.fakePhase = UITouchPhaseMoved;
  [e.coalesced setObject:@[ h, p ] forKey:p];
  [take touchesMoved:both withEvent:e];
  CHECK(pointed.count == 5 && !point_slots[0] && point_kinds[1] == 10 && point_x[1] == 145.25 &&
        point_pens[1][1] == .25 && point_kinds[2] == 14 && point_pens[2][1] == .5 &&
        !point_slots[3] && point_kinds[4] == 11 && point_pens[4][1] == .75 &&
        fabs(point_times[4] - point_times[1] - 3) < .01, "second contact retains delayed down and history");
  [take touchesCancelled:both withEvent:e];
  CHECK(pointed.count == 7 && !point_slots[5] && !point_slots[6], "page cancels both contacts");
  [take.view removeGestureRecognizer:take];
  fprintf(stderr, "EDITMENU delayed secondary pencil down + coalesced history + cancel checked\n");
}

// The page finger stays still throughout a complete pointer click. It cannot submit its earlier down
// after the click, whether it then moves vertically or a second finger arrives for a pinch.
static void page_across_click(UIView *v, int vid) {
  for (NSString *mode in @[ @"vertical", @"pinch" ]) {
    BOOL pinch = [mode isEqualToString:@"pinch"];
    mb_host_view_tell(vid, 2, mstr([mode stringByAppendingString:@" 8"]));
    MBTakeTouch *take = page_recognizer(v);
    double t = CACurrentMediaTime() - .060;
    FakeTouch *first = fake_touch(UITouchTypeDirect, 100, 120, t);
    NSSet *one = [NSSet setWithObject:first];
    [pointed removeAllObjects];
    [take touchesBegan:one withEvent:fake_event(one, 0)];
    CHECK(!pointed.count, "page down waits");
    FakeTouch *pointer = fake_touch(UITouchTypeIndirectPointer, 280, 120, t + .015);
    NSSet *ps = [NSSet setWithObject:pointer];
    NSSet *all = [ps setByAddingObject:first];
    [v touchesBegan:ps withEvent:fake_event(all, UIEventButtonMaskPrimary)];
    pointer.fakePhase = UITouchPhaseEnded;
    pointer.stamp = t + .025;
    [v touchesEnded:ps withEvent:fake_event(all, 0)];
    CHECK(pointed.count == 2 && point_kinds[0] == 0 && point_kinds[1] == 2, "pointer click delivered");
    NSSet *held = one;
    if (pinch) {
      FakeTouch *second = fake_touch(UITouchTypeDirect, 160, 120, t + .045);
      held = [one setByAddingObject:second];
      [take touchesBegan:[NSSet setWithObject:second] withEvent:fake_event(held, 0)];
    } else {
      first.fakePhase = UITouchPhaseMoved;
      first.stamp = t + .045;
      first.at = CGPointMake(100, 165);
      [take touchesMoved:one withEvent:fake_event(one, 0)];
    }
    for (FakeTouch *u in held) {
      u.fakePhase = UITouchPhaseEnded;
      u.stamp = t + .055;
    }
    [take touchesEnded:held withEvent:fake_event(held, 0)];
    for (NSUInteger i = 0; i < pointed.count && i < 8; i++)
      fprintf(stderr, "EDITMENU click during %s [%s] at %.3f ms\n", mode.UTF8String, pointed[i].UTF8String,
              point_times[i] - t * 1000);
    CHECK(pointed.count == 2, "old page down after click, %s", mode.UTF8String);
    [take.view removeGestureRecognizer:take];
  }
}

// Failed need not be observable after setState: returns. Check the callbacks the canvas actually receives,
// including moves and the lift of the rejected page finger after the pointer's own terminal event.
static void page_rejection(UIView *v, int vid) {
  mb_host_view_tell(vid, 2, mstr(@"vertical 8"));
  enum { PointerUp, PointerCancelled, SecondDown, Sideways, PendingUp, PendingCancelled };
  const char *cases[] = {"pointer up", "pointer cancelled", "second down", "sideways", "pending up", "pending cancelled"};
  for (int i = PointerUp; i <= PendingCancelled; i++) {
    MBTakeTouch *take = page_recognizer(v);
    double now = CACurrentMediaTime();
    FakeTouch *page = fake_touch(UITouchTypeDirect, 100, 120, now + 0.665);
    NSSet *one = [NSSet setWithObject:page];
    FakeEvent *event = fake_event(one, 0);
    [pointed removeAllObjects];
    [take touchesBegan:one withEvent:event];
    CHECK(!pointed.count, "pending page down");
    FakeTouch *pointer = fake_touch(UITouchTypeIndirectPointer, 280, 120, now);
    NSSet *ps = [NSSet setWithObject:pointer];
    if (i <= SecondDown) {
      NSString *down = sent(v, 0, ps, fake_event(ps, UIEventButtonMaskPrimary));
      CHECK([down isEqualToString:@"0 280 120 0 0"], "pointer owns canvas");
      [pointed removeAllObjects];
    }
    if (i == SecondDown) {
      FakeTouch *second = fake_touch(UITouchTypeDirect, 120, 120, now);
      [take touchesBegan:[NSSet setWithObject:second] withEvent:fake_event([one setByAddingObject:second], 0)];
    } else if (i == PendingUp) {
      [take touchesEnded:one withEvent:event];
    } else if (i == PendingCancelled) {
      [take touchesCancelled:one withEvent:event];
    } else {
      page.at = i == Sideways ? CGPointMake(140, 120) : CGPointMake(100, 160);
      [take touchesMoved:one withEvent:event];
    }
    CHECK(!pointed.count, "no takeover during %s", cases[i]);
    if (i <= SecondDown) {
      NSString *move = sent(v, 1, ps, fake_event(ps, UIEventButtonMaskPrimary));
      CHECK([move isEqualToString:@"1 280 120 0 0"], "pointer move preserved");
      BOOL cancel = i == PointerCancelled;
      NSString *end = sent(v, cancel ? 3 : 2, ps, fake_event(ps, 0));
      CHECK([end isEqualToString:(cancel ? @"3 280 120 0 0" : @"2 280 120 0 0")], "pointer end preserved");
      [pointed removeAllObjects];
    }
    page.at = CGPointMake(100, 185);
    [take touchesMoved:one withEvent:event];
    [take touchesEnded:one withEvent:event];
    fprintf(stderr, "EDITMENU page after %s: [%s]\n", cases[i], [pointed componentsJoinedByString:@" | "].UTF8String);
    CHECK(!pointed.count, "rejected finger replayed after %s", cases[i]);
    [take.view removeGestureRecognizer:take];
    FakeTouch *fresh = fake_touch(UITouchTypeDirect, 280, 140, CACurrentMediaTime());
    NSSet *fs = [NSSet setWithObject:fresh];
    sent(v, 0, fs, fake_event(fs, 0));
    int finger = point_ids[0];
    CHECK(pointed.count == 1 && point_kinds[0] == 10, "fresh down");
    sent(v, 2, fs, fake_event(fs, 0));
    CHECK(pointed.count == 1 && point_kinds[0] == 12 && point_ids[0] == finger, "fresh up");
  }
}

// A real hosted page and MBTakeTouch, with synthetic touches at three offsets from the host clock.
// Wait on the main queue between the original down and recognition, never in the frame callback.
static void page_clock(UIView *v, int vid, int index) {
  if (index == 6) {
    page_rejection(v, vid);
    page_input(v, vid);
    page_across_click(v, vid);
    stylus_input(v);
    mb_host_view_close(vid);
    return finish();
  }
  BOOL pinch = index >= 3;
  double offset = (double[]){0, -665, 665}[index % 3];
  NSString *mode = pinch ? @"pinch" : @"vertical";
  mb_host_view_tell(vid, 2, mstr([mode stringByAppendingString:@" 8"]));
  MBTakeTouch *take = page_recognizer(v);
  FakeTouch *first = fake_touch(UITouchTypeDirect, 100, 120, 0);
  NSSet *one = [NSSet setWithObject:first];
  FakeEvent *event = fake_event(one, 0);
  [pointed removeAllObjects];
  double start = mb_now_ms();
  first.stamp = (start + offset) / 1000;
  [take touchesBegan:one withEvent:event];
  UIGestureRecognizerState pending = take.state;
  CHECK(pending == UIGestureRecognizerStatePossible && !pointed.count, "page holds the first down");
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 200 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
    double now = mb_now_ms(), elapsed = now - start;
    NSSet *held = one;
    if (pinch) {
      FakeTouch *second = fake_touch(UITouchTypeDirect, 160, 120, (now + offset) / 1000);
      held = [NSSet setWithObjects:first, second, nil];
      [take touchesBegan:[NSSet setWithObject:second] withEvent:fake_event(held, 0)];
    } else {
      first.stamp = (now + offset) / 1000;
      first.fakePhase = UITouchPhaseMoved;
      first.at = CGPointMake(100, 160);
      [take touchesMoved:one withEvent:event];
    }
    UIGestureRecognizerState began = take.state;
    NSUInteger moves = pointed.count;
    for (FakeTouch *u in held) {
      u.stamp = (mb_now_ms() + offset) / 1000;
      u.fakePhase = UITouchPhaseEnded;
    }
    [take touchesEnded:held withEvent:fake_event(held, 0)];
    UIGestureRecognizerState ended = take.state;
    fprintf(stderr, "EDITMENU page %s offset %+.0f states %ld/%ld/%ld events [%s]\n", mode.UTF8String, offset,
            (long)pending, (long)began, (long)ended, [pointed componentsJoinedByString:@" | "].UTF8String);
    BOOL complete = pending == UIGestureRecognizerStatePossible && began == UIGestureRecognizerStateBegan &&
                    ended == UIGestureRecognizerStateEnded && moves == (pinch ? 3 : 2) && pointed.count == (pinch ? 5 : 3) &&
                    point_kinds[0] == 10 && point_kinds[1] == 11 && point_ids[0] == point_ids[1] &&
                    point_kinds[pointed.count - 1] == 12 && point_ids[pointed.count - 1] == point_ids[0] &&
                    (!pinch || (point_kinds[2] == 10 && point_kinds[3] == 12 && point_ids[2] != point_ids[0] &&
                                point_ids[3] == point_ids[2]));
    CHECK(complete, "incomplete page gesture");
    if (!complete) return finish();
    double delta = point_times[pinch ? 2 : 1] - point_times[0];
    fprintf(stderr, "EDITMENU page %s offset %+.0f ms elapsed %.3f ms delivered %.3f ms start error %.3f ms\n",
            mode.UTF8String, offset, elapsed, delta, point_times[0] - start);
    CHECK(elapsed >= 100 && fabs(delta - elapsed) < 10 && fabs(point_times[0] - start) < 10,
          "page clock: expected %.3f ms, got %.3f ms", elapsed, delta);
    [take.view removeGestureRecognizer:take];
    page_clock(v, vid, index + 1);
  });
}

static void frame(int32_t wid, double w, double h, double scale, double at) {
  (void)wid;
  (void)w, (void)h, (void)scale, (void)at;
  step++;
  if (step < wait_until) {
    mb_host_request_frame();
    return;
  }
  UIView<UITextInput> *v = field_view();
  static int phase;
  switch (phase++) {
    case 0: {
      CHECK(v != nil, "no MBView");
      if (!v) return finish();
      UIPasteboard.generalPasteboard.string = @"PASTED";
      field_says(@"hello world", 11, 0);
      CHECK(v.isFirstResponder, "the focused field's view is the first responder");
      // (the caret's menu, as the app asks for it: paste and select all)
      mb_host_text_menu(1, 20, 120, 2, 22, 4 | 8);
      wait_until = step + 45;
      break;
    }
    case 1: {
      CHECK([[v valueForKey:@"menuShown"] boolValue], "the edit menu is shown");
      CHECK(menus_asked > 0, "UIEditMenuInteraction asked the view for its menu");
      // (UIKit suggests every standard action it knows; the menu shows those the first responder can perform)
      NSMutableArray<NSString *> *shown = [NSMutableArray array];
      for (NSString *a in suggested)
        if ([v canPerformAction:NSSelectorFromString(a) withSender:nil]) [shown addObject:a];
      NSString *s = [shown componentsJoinedByString:@","];
      fprintf(stderr, "EDITMENU suggested %lu, shown over the caret: %s\n", (unsigned long)suggested.count,
              s.UTF8String);
      CHECK(([shown isEqualToArray:@[ @"paste:", @"select:", @"selectAll:" ]]),
            "the caret's menu: paste, Select, Select All: %s",
            s.UTF8String);
      // Select and an ordinary selection change can report the same range.
      [told removeAllObjects];
      [UIApplication.sharedApplication sendAction:@selector(select:) to:nil from:nil forEvent:nil];
      CHECK([told containsObject:@"text 15 '' 6 11"], "Select tells the field the word 6..11: %s",
            [told componentsJoinedByString:@" | "].UTF8String);
      CHECK(NSEqualRanges(sel_of(v), NSMakeRange(6, 5)), "the keyboard's copy picks 6..11");
      CHECK(![v canPerformAction:@selector(select:) withSender:nil], "no Select once something is picked");
      UITextRange *range = v.selectedTextRange;
      [v setSelectedTextRange:range];
      fprintf(stderr, "EDITMENU same range [%s]\n", [told componentsJoinedByString:@" | "].UTF8String);
      CHECK([told.lastObject isEqualToString:@"text 3 '' 6 11"], "ordinary selection stays kind 3");
      // the app's menu over the word now (cut, copy, paste, select all); copy and select all as the field's keys
      mb_host_set_ime(1, 20, 120, 2, 22, mstr(@"hello world"), 6, 11);
      mb_host_text_menu(1, 20, 120, 60, 22, 1 | 2 | 4 | 8);
      NSMutableArray<NSString *> *over = [NSMutableArray array];
      for (NSString *a in suggested)
        if ([v canPerformAction:NSSelectorFromString(a) withSender:nil]) [over addObject:a];
      fprintf(stderr, "EDITMENU shown over the word: %s\n", [over componentsJoinedByString:@","].UTF8String);
      CHECK(([over isEqualToArray:@[ @"cut:", @"copy:", @"paste:", @"selectAll:" ]]),
            "the word's menu: cut, copy, paste, Select All");
      [told removeAllObjects];
      [UIApplication.sharedApplication sendAction:@selector(copy:) to:nil from:nil forEvent:nil];
      [UIApplication.sharedApplication sendAction:@selector(selectAll:) to:nil from:nil forEvent:nil];
      CHECK([told containsObject:@"key 13 0"] && [told containsObject:@"key 12 0"], "copy and select all as keys: %s",
            [told componentsJoinedByString:@" | "].UTF8String);
      // paste: the pasteboard's words, read as the person chose it, put in as typed (text kind 8)
      [told removeAllObjects];
      [UIApplication.sharedApplication sendAction:@selector(paste:) to:nil from:nil forEvent:nil];
      CHECK([told containsObject:@"text 8 'PASTED' 0 0"], "paste puts the pasteboard's words: %s",
            [told componentsJoinedByString:@" | "].UTF8String);
      // HTML on it (hostapi ime_action_rich): the app's ⌘V in a document that takes it, with words beside it or none;
      // an ordinary field's words (of HTML alone those the system itself makes of it, where it does)
      NSString *key = [NSString stringWithFormat:@"key %d 8", 1000 + 'v'];
      NSData *html = [@"<b>W</b>" dataUsingEncoding:NSUTF8StringEncoding];
      NSArray *clips = @[ @{@"public.utf8-plain-text" : @"W", @"public.html" : html}, @{@"public.html" : html} ];
      for (int i = 0; i < 2; i++) {
        uint64_t seqBefore = 0;
        mb_ios_pasteboard_probe_status(&seqBefore, NULL, NULL);
        UIPasteboard.generalPasteboard.items = @[ clips[i] ];
        uint64_t seqAfter = 0;
        BOOL probed = NO, stale = YES;
        NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:2.0];
        while ([deadline timeIntervalSinceNow] > 0.0) {
          mb_ios_pasteboard_probe_status(&seqAfter, &probed, &stale);
          if (probed && !stale && seqAfter > seqBefore) break;
          [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
        }
        CHECK(probed && !stale && seqAfter > seqBefore,
              "async probe advanced after pasteboard write %d: seq %llu -> %llu probed=%d stale=%d",
              i, (unsigned long long)seqBefore, (unsigned long long)seqAfter, probed, stale);
        for (int rich = 0; rich < 2; rich++) {
          field_says(@"hello world", 11, rich ? 8 : 0);
          NSString *said = UIPasteboard.generalPasteboard.string;
          CHECK(i || [said isEqualToString:@"W"], "the words beside it: %s", said.UTF8String);
          NSString *typed = [NSString stringWithFormat:@"text 8 '%@' 0 0", said];
          BOOL expected = (rich || said.length > 0);
          BOOL offered = [v canPerformAction:@selector(paste:) withSender:nil];
          CHECK(offered == expected, "Paste offered, HTML%s, document %d: %d", i ? " alone" : " and words", rich, offered);
          [told removeAllObjects];
          [v paste:nil];
          NSString *got = [told componentsJoinedByString:@" | "];
          CHECK([told containsObject:key] == rich && [told containsObject:typed] == (!rich && said.length > 0),
                "what the paste tells, HTML%s, document %d: %s", i ? " alone" : " and words", rich, got.UTF8String);
        }
      }
      // words alone in a document: as ever
      UIPasteboard.generalPasteboard.string = @"PASTED";
      [told removeAllObjects];
      [v paste:nil];
      CHECK([told containsObject:@"text 8 'PASTED' 0 0"] && ![told containsObject:key], "a document's words alone: %s",
            [told componentsJoinedByString:@" | "].UTF8String);
      // read back: the HTML the host itself put there, with its words
      mb_host_clipboard_set_html(mstr(@"你好"), mstr(@"<i>你好</i>"));
      html_read = mb_host_clip_read();
      CHECK(html_read > 0, "a read begun");
      mb_host_text_menu(0, 0, 0, 0, 0, 0);
      wait_until = step + 20;
      break;
    }
    case 2: {
      CHECK(mb_host_clip_state(html_read) == 1, "the clipboard read");
      NSString *html = nstr(mb_host_clip_html(html_read)), *words = nstr(mb_host_clip_text(html_read));
      CHECK([html isEqualToString:@"<meta charset=\"utf-8\"><i>你好</i>"] && [words isEqualToString:@"你好"],
            "HTML read back: %s, %s", html.UTF8String, words.UTF8String);
      mb_host_clip_end(html_read);
      CHECK(![[v valueForKey:@"menuShown"] boolValue], "the menu put away");
      // the keyboard each kind of field asks for (hostapi ime_action, said before every set_ime): a plain field's, a
      // number's, a number with a fraction's the decimal pad, focus moving between them and back
      struct {
        int kind;
        UIKeyboardType type;
        UIReturnKeyType ret;
        UITextAutocorrectionType correct;
      } kinds[] = {
          {0, UIKeyboardTypeDefault, UIReturnKeyDefault, UITextAutocorrectionTypeDefault},
          {3, UIKeyboardTypeNumbersAndPunctuation, UIReturnKeyDone, UITextAutocorrectionTypeDefault},
          {7, UIKeyboardTypeDecimalPad, UIReturnKeyDone, UITextAutocorrectionTypeNo},
          {0, UIKeyboardTypeDefault, UIReturnKeyDefault, UITextAutocorrectionTypeDefault},
          {8, UIKeyboardTypeDefault, UIReturnKeyDefault, UITextAutocorrectionTypeDefault},
          {7, UIKeyboardTypeDecimalPad, UIReturnKeyDone, UITextAutocorrectionTypeNo},
          {3, UIKeyboardTypeNumbersAndPunctuation, UIReturnKeyDone, UITextAutocorrectionTypeDefault},
      };
      for (size_t i = 0; i < sizeof kinds / sizeof kinds[0]; i++) {
        field_says(@"1.5", 3, kinds[i].kind);
        CHECK(v.isFirstResponder, "kind %d: the field's view keeps the keyboard", kinds[i].kind);
        CHECK(v.keyboardType == kinds[i].type, "kind %d: keyboard %ld, want %ld", kinds[i].kind, (long)v.keyboardType,
              (long)kinds[i].type);
        CHECK(v.returnKeyType == kinds[i].ret, "kind %d: return key %ld, want %ld", kinds[i].kind, (long)v.returnKeyType,
              (long)kinds[i].ret);
        CHECK(v.autocorrectionType == kinds[i].correct, "kind %d: corrections %ld", kinds[i].kind,
              (long)v.autocorrectionType);
        CHECK(kinds[i].kind != 8 || v.spellCheckingType == UITextSpellCheckingTypeDefault, "a document's words checked as a plain field's");
      }
      fprintf(stderr, "EDITMENU keyboards: plain, number, decimal pad as each kind says\n");
      // (a key catcher's keyboard the plain one, whatever kind was said)
      field_says(@"hello world", 11, 0);
      // the word UIKit's tokenizer picks round the caret
      expect_word(v, @"hello world", 11, @"world");       // the end
      expect_word(v, @"hello world", 5, @"hello");        // a word's end, before a space
      expect_word(v, @"hello world", 6, @"world");        // a word's start, after a space
      expect_word(v, @"hello world", 2, @"hello");        // inside a word
      expect_word(v, @"hello   world", 7, nil);           // in the middle of spaces: nothing far off
      expect_word(v, @"hello.world", 5, @"hello");        // words touching at punctuation: the one the caret ends
      expect_word(v, @"   ", 1, nil);                     // spaces alone
      expect_word(v, @"naïve", 6, @"naïve");  // a letter with a combining mark, whole
      NSRange cjk = select_at(v, @"你好世界", 4);
      CHECK(cjk.location != NSNotFound && NSMaxRange(cjk) == 4 && cjk.location > 0, "CJK: a word ending at the caret");
      expect_word(v, @"ok \U0001F44D\U0001F3FD", 7, @"\U0001F44D\U0001F3FD");     // an emoji with its skin tone, whole
      expect_word(v, @"ok \U0001F44D\U0001F3FD go", 3, @"\U0001F44D\U0001F3FD");  // the one the caret starts
      // composing: no Select
      field_says(@"hello world", 11, 0);
      [v setMarkedText:@"ni" selectedRange:NSMakeRange(2, 0)];
      CHECK(![v canPerformAction:@selector(select:) withSender:nil], "no Select while composing");
      [v unmarkText];
      // The field commits "ni" when a hand selects "hello". A selection alone is ignored while UIKit owns the mark.
      field_says(@"hello ", 6, 0);
      [v setMarkedText:@"ni" selectedRange:NSMakeRange(2, 0)];
      mb_host_set_ime(1, 20, 120, 2, 22, mstr(@"hello ni"), 0, 5);
      CHECK(v.markedTextRange && NSEqualRanges(sel_of(v), NSMakeRange(8, 0)), "marked range guards the caret");
      mb_host_ime_let_go();
      mb_host_set_ime(1, 20, 120, 2, 22, mstr(@"hello ni"), 0, 5);
      CHECK(!v.markedTextRange && NSEqualRanges(sel_of(v), NSMakeRange(0, 5)), "mark cleared before selection");
      fprintf(stderr, "EDITMENU marked after let_go: %s, selection %s\n", v.markedTextRange ? "active" : "none",
              NSStringFromRange(sel_of(v)).UTF8String);
      // a secret: no Select, no copy or cut
      field_says(@"hunter2", 7, 4);
      mb_host_text_menu(1, 20, 120, 2, 22, 4 | 8);
      CHECK(![v canPerformAction:@selector(select:) withSender:nil], "no Select in a secret");
      CHECK(![v canPerformAction:@selector(copy:) withSender:nil] &&
                ![v canPerformAction:@selector(cut:) withSender:nil],
            "no copy or cut in a secret");
      mb_host_text_menu(0, 0, 0, 0, 0, 0);
      // an empty field: paste alone
      field_says(@"", 0, 0);
      CHECK(![v canPerformAction:@selector(select:) withSender:nil], "no Select in an empty field");
      CHECK([v canPerformAction:@selector(paste:) withSender:nil], "paste in an empty field");
      // a long field: Select asked round the caret, not by going through all of it
      NSMutableString *big = [NSMutableString string];
      for (int i = 0; i < 40000; i++) [big appendString:@"word "];
      field_says(big, (int)big.length - 1, 0);
      double t0 = CACurrentMediaTime();
      for (int i = 0; i < 100; i++) [v canPerformAction:@selector(select:) withSender:nil];
      double ms = (CACurrentMediaTime() - t0) * 1000.0 / 100.0;
      field_says(@"word", 4, 0);
      t0 = CACurrentMediaTime();
      for (int i = 0; i < 100; i++) [v canPerformAction:@selector(select:) withSender:nil];
      double ms_small = (CACurrentMediaTime() - t0) * 1000.0 / 100.0;
      fprintf(stderr, "EDITMENU canPerformAction select: %.4f ms at the end of %lu UTF-16, %.4f ms in 4\n", ms,
              (unsigned long)big.length, ms_small);
      mb_host_set_ime(0, 0, 0, 0, 0, mstr(@""), 0, 0);
      // where each touch goes, by its own type: an iPad's pointer's as a mouse's (kinds 0-3, its button, event_finger
      // 0 while it is handled), a finger's as a finger's (10-14, its id, event_finger not said); and one source's
      // gesture at a time, the first press taken holding the canvas till all it took are let go or called off
      double t0s = CACurrentMediaTime();
      {
        // Use the same mixed touches on either revision. Record every forwarded callback for field replay.
        FakeTouch *a = fake_touch(UITouchTypeDirect, 280, 140, t0s);
        FakeTouch *b = fake_touch(UITouchTypeIndirectPointer, 14, 20, t0s + 0.02);
        NSSet *ab = [NSSet setWithObjects:a, b, nil];
        NSSet *aset = [NSSet setWithObject:a], *bset = [NSSet setWithObject:b];
        FakeEvent *ev = fake_event(ab, UIEventButtonMaskPrimary);
#define TRACE(n, kind, set, event) fprintf(stderr,"EDITMENU TRACE %d [%s]\n", n, sent(v, kind, set, event).UTF8String)
        TRACE(0, 0, aset, fake_event(aset, 0));
        TRACE(1, 0, bset, ev);
        a.at = CGPointMake(280, 120); a.stamp += 0.04;
        TRACE(2, 1, aset, ev);
        a.stamp += 0.02;
        TRACE(3, 2, aset, ev);
        b.at = CGPointMake(22, 20); b.stamp += 0.06;
        TRACE(4, 1, bset, fake_event(bset, UIEventButtonMaskPrimary));
        b.stamp += 0.04;
        TRACE(5, 2, bset, fake_event(bset, 0));
#undef TRACE
      }
      FakeTouch *p = fake_touch(UITouchTypeIndirectPointer, 40, 130, t0s);
      NSSet *ps = [NSSet setWithObject:p];
      NSString *got = sent(v, 0, ps, fake_event(ps, UIEventButtonMaskPrimary));
      fprintf(stderr, "EDITMENU touch pointer down: %s\n", got.UTF8String);
      CHECK([got isEqualToString:@"0 40 130 0 0"], "a pointer's press a mouse's: %s", got.UTF8String);
      p.at = CGPointMake(90, 131), p.stamp = t0s + 0.016;
      FakeEvent *e = fake_event(ps, UIEventButtonMaskPrimary);
      [e.coalesced setObject:@[ fake_touch(UITouchTypeIndirectPointer, 60, 130, t0s + 0.008), p ] forKey:p];
      got = sent(v, 1, ps, e);
      fprintf(stderr, "EDITMENU touch pointer moved: %s\n", got.UTF8String);
      CHECK([got isEqualToString:@"1 90 131 0 0"], "a pointer's move one mouse move, its latest: %s", got.UTF8String);
      got = sent(v, 2, ps, fake_event(ps, 0));
      CHECK([got isEqualToString:@"2 90 131 0 0"], "a pointer let go a mouse's up: %s", got.UTF8String);
      // the secondary button: its own on the down and the up, whatever is held as it lets go
      FakeTouch *r = fake_touch(UITouchTypeIndirectPointer, 50, 140, t0s + 0.1);
      NSSet *rs = [NSSet setWithObject:r];
      got = sent(v, 0, rs, fake_event(rs, UIEventButtonMaskSecondary));
      NSString *up = sent(v, 2, rs, fake_event(rs, 0));
      fprintf(stderr, "EDITMENU touch secondary: %s / %s\n", got.UTF8String, up.UTF8String);
      CHECK([got isEqualToString:@"0 50 140 2 0"] && [up isEqualToString:@"2 50 140 2 0"],
            "the secondary button: %s / %s", got.UTF8String, up.UTF8String);
      // (each run of a gesture's callbacks: what was handed on, briefly, kind:x:event_finger each)
      __block double at = t0s + 1.0;
      NSString *(^step)(int, NSArray<FakeTouch *> *, NSArray<NSValue *> *) =
          ^NSString *(int phase, NSArray<FakeTouch *> *us, NSArray<NSValue *> *to) {
            at += 0.016;
            for (NSUInteger k = 0; k < us.count; k++) {
              us[k].stamp = at + k * 0.001;
              if (k < to.count) us[k].at = to[k].CGPointValue;
            }
            NSSet *set = [NSSet setWithArray:us];
            NSString *line = sent(v, phase, set, fake_event(set, phase == 0 ? UIEventButtonMaskPrimary : 0));
            NSMutableArray *b = [NSMutableArray array];
            for (NSString *x in line.length ? [line componentsSeparatedByString:@" | "] : @[]) {
              NSArray *w = [x componentsSeparatedByString:@" "];
              [b addObject:[NSString stringWithFormat:@"%@:%@:%@", w[0], w[1], w[4]]];
            }
            return [b componentsJoinedByString:@","];
          };
#define PT(x, y) [NSValue valueWithCGPoint:CGPointMake(x, y)]
#define EXPECT(got_, want_, what_)                                                                  \
  do {                                                                                              \
    NSString *g_ = (got_);                                                                          \
    fprintf(stderr, "EDITMENU gesture %s: %s\n", what_, g_.UTF8String);                           \
    CHECK([g_ isEqualToString:want_], "%s: want '%s', got '%s'", what_, [want_ UTF8String],       \
          g_.UTF8String);                                                                           \
  } while (0)
      // 1. a finger first: a pointer's press meanwhile turned away whole, its moves, let-go after the finger's too
      FakeTouch *f = fake_touch(UITouchTypeDirect, 100, 300, at);
      p = fake_touch(UITouchTypeIndirectPointer, 40, 130, at);
      EXPECT(step(0, @[ f ], @[]), @"10:100:-1", "finger first, down");
      EXPECT(step(0, @[ p ], @[]), @"", "finger first, the pointer's press turned away");
      EXPECT(step(1, @[ f, p ], (@[ PT(110, 280), PT(60, 130) ])), @"11:110:-1", "finger first, both moved");
      EXPECT(step(2, @[ f ], @[]), @"12:110:-1", "finger first, the finger let go");
      EXPECT(step(1, @[ p ], @[ PT(80, 130) ]), @"", "finger first, the pointer's moves after it none");
      EXPECT(step(2, @[ p ], @[]), @"", "finger first, the pointer's let-go none");
      p = fake_touch(UITouchTypeIndirectPointer, 40, 130, at);
      EXPECT(step(0, @[ p ], @[]), @"0:40:0", "a new pointer's press after, its own");
      EXPECT(step(2, @[ p ], @[]), @"2:40:0", "a new pointer's press after, let go");
      // 2. a pointer first: fingers meanwhile turned away whole, its drag its own
      p = fake_touch(UITouchTypeIndirectPointer, 40, 130, at);
      f = fake_touch(UITouchTypeDirect, 100, 300, at);
      EXPECT(step(0, @[ p ], @[]), @"0:40:0", "pointer first, down");
      EXPECT(step(0, @[ f ], @[]), @"", "pointer first, a finger turned away");
      EXPECT(step(1, @[ p, f ], (@[ PT(90, 130), PT(110, 280) ])), @"1:90:0", "pointer first, both moved");
      EXPECT(step(2, @[ p ], @[]), @"2:90:0", "pointer first, the pointer let go");
      EXPECT(step(1, @[ f ], @[ PT(120, 260) ]), @"", "pointer first, the finger's moves after it none");
      EXPECT(step(3, @[ f ], @[]), @"", "pointer first, the finger's call-off none");
      f = fake_touch(UITouchTypeDirect, 100, 300, at);
      EXPECT(step(0, @[ f ], @[]), @"10:100:-1", "a new finger after, its own");
      EXPECT(step(2, @[ f ], @[]), @"12:100:-1", "a new finger after, let go");
      // 3. both down in one callback at one moment: the finger's; the pointer's none, its call-off none
      f = fake_touch(UITouchTypeDirect, 100, 300, at);
      p = fake_touch(UITouchTypeIndirectPointer, 40, 130, at);
      at += 0.016;
      f.stamp = p.stamp = at;
      NSSet *both = [NSSet setWithObjects:f, p, nil];
      got = sent(v, 0, both, fake_event(both, UIEventButtonMaskPrimary));
      EXPECT([got componentsSeparatedByString:@" "][0], @"10", "one moment, the finger's");
      CHECK(![got containsString:@"|"], "one moment, the pointer's none: %s", got.UTF8String);
      EXPECT(step(3, @[ f, p ], @[]), @"13:100:-1", "one moment, called off: the finger's alone");
      // 4. after a call-off, a new gesture of either: a pointer's, then a finger's
      p = fake_touch(UITouchTypeIndirectPointer, 40, 130, at);
      EXPECT(step(0, @[ p ], @[]), @"0:40:0", "after a call-off, a pointer's press");
      EXPECT(step(3, @[ p ], @[]), @"3:40:0", "the pointer's called off");
      f = fake_touch(UITouchTypeDirect, 100, 300, at);
      EXPECT(step(0, @[ f ], @[]), @"10:100:-1", "then a finger's");
      EXPECT(step(2, @[ f ], @[]), @"12:100:-1", "then let go");
      // 5. one callback, the pointer's down first in time: the pointer's; the finger's none
      p = fake_touch(UITouchTypeIndirectPointer, 40, 130, at);
      f = fake_touch(UITouchTypeDirect, 100, 300, at);
      EXPECT(step(0, @[ p, f ], @[]), @"0:40:0", "one callback, the pointer first in time");
      EXPECT(step(2, @[ p, f ], @[]), @"2:40:0", "one callback, let go: the pointer's alone");
      // 6. two fingers, a pointer's press between them turned away; a batch's last finger sample an 11; the first
      // let go, the second on
      FakeTouch *f1 = fake_touch(UITouchTypeDirect, 100, 300, at), *f2 = fake_touch(UITouchTypeDirect, 200, 300, at);
      p = fake_touch(UITouchTypeIndirectPointer, 40, 130, at);
      EXPECT(step(0, @[ f1 ], @[]), @"10:100:-1", "two fingers, the first");
      EXPECT(step(0, @[ p ], @[]), @"", "two fingers, the pointer's press between turned away");
      EXPECT(step(0, @[ f2 ], @[]), @"10:200:-1", "two fingers, the second");
      at += 0.016;
      f1.at = CGPointMake(130, 300), f1.stamp = at + 0.012;
      f2.at = CGPointMake(230, 300), f2.stamp = at + 0.012;
      p.at = CGPointMake(60, 130), p.stamp = at + 0.016;
      NSSet *three = [NSSet setWithObjects:f1, f2, p, nil];
      e = fake_event(three, 0);
      [e.coalesced setObject:@[ fake_touch(UITouchTypeDirect, 115, 300, at + 0.004), f1 ] forKey:f1];
      got = sent(v, 1, three, e);
      NSMutableArray *ks = [NSMutableArray array];
      for (NSString *x in [got componentsSeparatedByString:@" | "])
        [ks addObject:[x componentsSeparatedByString:@" "][0]];
      EXPECT([ks componentsJoinedByString:@","], @"14,14,11", "two fingers moved, the pointer's none, the last 11");
      EXPECT(step(2, @[ f1 ], @[]), @"12:130:-1", "two fingers, the first let go");
      EXPECT(step(1, @[ f2 ], @[ PT(240, 300) ]), @"11:240:-1", "two fingers, the second on");
      EXPECT(step(2, @[ f2, p ], @[]), @"12:240:-1", "two fingers, the second let go; the pointer's none");
      // 7. One UIEvent, the new down delivered before the old end. The current owner still gets its end.
      f = fake_touch(UITouchTypeDirect, 100, 300, at);
      p = fake_touch(UITouchTypeIndirectPointer, 40, 130, at);
      EXPECT(step(0, @[ f ], @[]), @"10:100:-1", "same event, finger down");
      f.fakePhase = UITouchPhaseEnded;
      e = fake_event([NSSet setWithObjects:f, p, nil], UIEventButtonMaskPrimary);
      EXPECT(sent(v, 0, [NSSet setWithObject:p], e), @"", "same event, pointer began before finger end");
      got = sent(v, 2, [NSSet setWithObject:f], e);
      CHECK([got hasPrefix:@"12 100 300 "], "same event lost finger end: %s", got.UTF8String);
      fprintf(stderr, "EDITMENU same event finger end [%s]\n", got.UTF8String);
      EXPECT(step(2, @[ p ], @[]), @"", "same event, no orphan pointer up");
      p = fake_touch(UITouchTypeIndirectPointer, 40, 130, at);
      f = fake_touch(UITouchTypeDirect, 100, 300, at);
      EXPECT(step(0, @[ p ], @[]), @"0:40:0", "same event, pointer down");
      p.fakePhase = UITouchPhaseCancelled;
      e = fake_event([NSSet setWithObjects:f, p, nil], 0);
      EXPECT(sent(v, 0, [NSSet setWithObject:f], e), @"", "same event, finger began before pointer cancel");
      EXPECT(sent(v, 3, [NSSet setWithObject:p], e), @"3 40 130 0 0", "same event, pointer cancel");
      EXPECT(step(1, @[ f ], @[]), @"", "same event, no orphan finger move");
      EXPECT(step(2, @[ f ], @[]), @"", "same event, no orphan finger up");
      // 8. A lost callback: cancel in the app before starting a new gesture.
      f = fake_touch(UITouchTypeDirect, 100, 300, at);
      EXPECT(step(0, @[ f ], @[]), @"10:100:-1", "a finger whose end is never told");
      f.fakePhase = UITouchPhaseEnded;
      p = fake_touch(UITouchTypeIndirectPointer, 40, 130, at);
      EXPECT(step(0, @[ p ], @[]), @"13:100:-1,0:40:0", "close the stale press before the next down");
      EXPECT(step(2, @[ f ], @[]), @"", "stale end ignored");
      FakeTouch *other = fake_touch(UITouchTypeIndirectPointer, 60, 130, at);
      EXPECT(step(0, @[ other ], @[]), @"", "a second pointer cannot replace the first");
      EXPECT(step(2, @[ p ], @[]), @"2:40:0", "original pointer up");
      EXPECT(step(2, @[ other ], @[]), @"", "no second pointer up");
      // 9. A page takeover and the canvas share ownership, including partial cancellation.
      MBTakeTouch *take = [[MBTakeTouch alloc] initWithTarget:nil action:nil];
      void (^page)(int, FakeTouch *) = ^(int k, FakeTouch *u) {
        [pointed removeAllObjects];
        [take canvasTouch:k of:u at:u.at time:u.timestamp];
      };
      f = fake_touch(UITouchTypeDirect, 100, 300, at);
      p = fake_touch(UITouchTypeIndirectPointer, 40, 130, at);
      EXPECT(step(0, @[ p ], @[]), @"0:40:0", "pointer before page");
      page(10, f);
      CHECK(!pointed.count, "page down blocked");
      EXPECT(step(2, @[ p ], @[]), @"2:40:0", "pointer before page up");
      page(11, f);
      CHECK(!pointed.count, "no page move after pointer up");
      page(12, f);
      CHECK(!pointed.count, "no page up after pointer up");
      f = fake_touch(UITouchTypeDirect, 100, 300, at);
      page(10, f);
      CHECK(pointed.count == 1 && [pointed[0] hasPrefix:@"10 100 300 "], "page down");
      p = fake_touch(UITouchTypeIndirectPointer, 40, 130, at);
      EXPECT(step(0, @[ p ], @[]), @"", "page before pointer");
      f2 = fake_touch(UITouchTypeDirect, 200, 300, at);
      EXPECT(step(0, @[ f2 ], @[]), @"10:200:-1", "second finger on canvas");
      EXPECT(step(3, @[ f2 ], @[]), @"13:100:-1,13:200:-1", "cancel both page and canvas fingers");
      page(11, f);
      CHECK(!pointed.count, "no page move after cancellation");
      page(12, f);
      CHECK(!pointed.count, "no page lift after cancellation");
      EXPECT(step(2, @[ p ], @[]), @"", "rejected pointer still ignored");
      p = fake_touch(UITouchTypeIndirectPointer, 40, 130, at);
      EXPECT(step(0, @[ p ], @[]), @"0:40:0", "new pointer after page cancellation");
      EXPECT(step(2, @[ p ], @[]), @"2:40:0", "new pointer released");
#undef EXPECT
#undef PT
      int32_t vid = mb_host_view_open(2, mstr(@"<p>page</p>"));
      CHECK(vid > 0, "open page");
      if (!vid) return finish();
      mb_host_view_place(vid, 0, 0, 250, 250, 0, 0, 250, 250, 0, 0, 0, 0, 1);
      return page_clock(v, vid, 0);
    }
    default: return;  // page_clock owns the rest of the test
  }
  mb_host_request_frame();
}

int main(void) {
  @autoreleasepool {
    told = [NSMutableArray array];
    suggested = [NSMutableArray array];
    pointed = [NSMutableArray array];
    // (what the system suggests as the menu is asked for: logged, then the host's own answer)
    Class c = NSClassFromString(@"MBView");
    SEL s = @selector(editMenuInteraction:menuForConfiguration:suggestedActions:);
    Method m = class_getInstanceMethod(c, s);
    IMP orig = method_getImplementation(m);
    method_setImplementation(
        m, imp_implementationWithBlock(^UIMenu *(id me, UIEditMenuInteraction *i, UIEditMenuConfiguration *cf,
                                                 NSArray<UIMenuElement *> *sug) {
          menus_asked++;
          [suggested removeAllObjects];
          NSMutableArray<UIMenuElement *> *q = [sug mutableCopy];
          while (q.count) {
            UIMenuElement *e = q.firstObject;
            [q removeObjectAtIndex:0];
            if ([e isKindOfClass:UIMenu.class]) [q addObjectsFromArray:((UIMenu *)e).children];
            else if ([e isKindOfClass:UICommand.class])
              [suggested addObject:NSStringFromSelector(((UICommand *)e).action)];
            else if ([e isKindOfClass:UIAction.class]) [suggested addObject:((UIAction *)e).identifier ?: e.title];
          }
          return ((UIMenu * (*)(id, SEL, id, id, id)) orig)(me, s, i, cf, sug);
        }));
    mb_host_run(mstr(@"edit menu"), frame, on_pointer, on_wheel, on_key, on_text);
  }
  return 0;
}
