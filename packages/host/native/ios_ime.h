// iOS soft keyboard responder and marked-text transitions (ios_app.m, packages/host/tests/ios_ime_test.m).
// Keeps UIKit firstResponder synchronized with MBView.imeActive, clears marked composition before resigning, and
// distinguishes user dismissal of a settled on-screen soft keyboard from off-screen / hardware-keyboard / Continuity
// WillHide notifications (such as macOS iPhone Mirroring).

@protocol MBImeDelegate <NSObject>
- (void)textWillChange:(id)textInput;
- (void)textDidChange:(id)textInput;
- (void)selectionWillChange:(id)textInput;
- (void)selectionDidChange:(id)textInput;
@end

// field_session, let_go and set_ime may all describe one edit. Ending a mark needs an immediate notification,
// otherwise set_ime can include the reset in its own change. A standalone reset is sent by the main queue.
typedef enum { MB_IME_NO_RESET, MB_IME_RESET_PENDING, MB_IME_MARK_ENDED, MB_IME_RESET_SENT } MBImeReset;

// A keyboard extension can revise a sentence with a burst of deletes and one write, already in flight
// when the field is cleared. Only an empty delete within 600 ms arms a write, and only for 100 ms.
typedef struct {
  enum { MB_IME_IDLE, MB_IME_CLEARED, MB_IME_DELETED, MB_IME_DISCARD } stage;
  double clearedAtMs, staleDeleteAtMs;
} MBImeRevision;

static inline MBImeRevision mb_ime_revision(MBImeRevision old, BOOL deleting, double nowMs) {
  if (deleting) {
    if (old.stage != MB_IME_IDLE && nowMs >= old.clearedAtMs && nowMs - old.clearedAtMs <= 600)
      return (MBImeRevision){MB_IME_DELETED, old.clearedAtMs, nowMs};
  } else if (old.stage == MB_IME_DELETED && nowMs >= old.staleDeleteAtMs && nowMs - old.staleDeleteAtMs <= 100) {
    return (MBImeRevision){MB_IME_DISCARD, old.clearedAtMs, 0};
  }
  return (MBImeRevision){0};
}

@protocol MBImeView <NSObject>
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
@property(nonatomic, readonly) BOOL isFirstResponder;
- (id<MBImeDelegate>)imeInputDelegate;
- (BOOL)becomeFirstResponder;
- (BOOL)resignFirstResponder;
@end

static inline NSRange mb_ime_clamp_sel(NSString *text, NSInteger a, NSInteger b) {
  NSUInteger start = MIN((NSUInteger)MAX(0, a), text.length);
  NSUInteger end = MIN((NSUInteger)MAX(a, b), text.length);
  return NSMakeRange(start, end - start);
}

// One host edit. A nil text moves only the selection. UIKit may call back into UITextInput at any of these
// four points: those calls must not echo an old edit into the field the host is synchronizing.
static inline void mb_ime_sync(id<MBImeView> v, NSString *text, NSRange sel) {
  id<MBImeDelegate> d = [v imeInputDelegate];
  v.imeSyncDepth++;
  [d selectionWillChange:v];
  if (text) {
    [d textWillChange:v];
    v.marked = NSMakeRange(NSNotFound, 0);
    v.doc = text;
  }
  v.sel = sel;
  if (text) [d textDidChange:v];
  [d selectionDidChange:v];
  v.imeSyncDepth--;
}

static inline void mb_ime_reset_doc(id<MBImeView> v) {
  NSString *doc = v.doc ?: @"";
  mb_ime_sync(v, doc, mb_ime_clamp_sel(doc, (NSInteger)v.sel.location, (NSInteger)NSMaxRange(v.sel)));
}

static inline void mb_ime_flush_reset(id<MBImeView> v) {
  MBImeReset reset = v.imeReset;
  if (reset != MB_IME_RESET_PENDING && reset != MB_IME_MARK_ENDED) return;
  v.imeReset = MB_IME_RESET_SENT;
  if (reset == MB_IME_RESET_PENDING && v.imeActive && v.isFirstResponder) mb_ime_reset_doc(v);
}

// An input arriving before the queue drains belongs after the reset. Finish it before echoing the key.
static inline BOOL mb_ime_begin_input(id<MBImeView> v) {
  if (v.imeSyncDepth > 0) return NO;
  mb_ime_flush_reset(v);
  v.imeReset = MB_IME_NO_RESET;
  return YES;
}

// A voice IME can keep revising committed words without a mark, even when the words themselves are unchanged.
static inline void mb_ime_let_go(id<MBImeView> v) {
  if (!v) return;
  if (v.marked.location != NSNotFound) {
    v.imeReset = MB_IME_MARK_ENDED;
    mb_ime_reset_doc(v);  // a mark must be gone before the next selection is put
  } else {
    if (!v.imeActive || !v.isFirstResponder || v.imeReset == MB_IME_RESET_PENDING || v.imeReset == MB_IME_MARK_ENDED)
      return;
    v.imeReset = MB_IME_RESET_PENDING;
  }
  dispatch_async(dispatch_get_main_queue(), ^{ mb_ime_flush_reset(v); });
}

static inline void mb_ime_forget_revision(id<MBImeView> v) {
  v.imeRevision = (MBImeRevision){0};
  v.imeReset = MB_IME_NO_RESET;
}

// A replacement addresses the document the keyboard read. Clamping a stale range to (0, 0) would insert
// the revision into a field that has already been cleared.
static inline BOOL mb_ime_valid_range(BOOL present, NSInteger a, NSInteger b, NSUInteger length) {
  return present && a >= 0 && b >= a && (NSUInteger)b <= length;
}

static inline BOOL mb_ime_edit(id<MBImeView> v, BOOL deleting, BOOL keyCatching, double nowMs) {
  BOOL empty = !keyCatching && !v.doc.length && v.marked.location == NSNotFound && v.imeActive && v.isFirstResponder;
  MBImeRevision next = empty ? mb_ime_revision(v.imeRevision, deleting, nowMs) : (MBImeRevision){0};
  v.imeRevision = next;
  if (next.stage != MB_IME_DISCARD) return NO;
  mb_ime_sync(v, @"", NSMakeRange(0, 0));
  return YES;
}

static inline void mb_ime_note_delete(id<MBImeView> v, BOOL keyCatching, double nowMs) {
  mb_ime_edit(v, YES, keyCatching, nowMs);
}

static inline BOOL mb_ime_drop_revision(id<MBImeView> v, NSString *text, BOOL keyCatching, double nowMs) {
  return text.length && mb_ime_edit(v, NO, keyCatching, nowMs);
}

// Another field than before takes what is typed (or a document, a key catcher, none; or the same one begun anew by the
// app: ime_field_session), told before its words come (mb_ime_set). What was composed in the last one ends there, as on
// the other hosts: the view stays active from the one to the other, and the keyboard went on composing it into the next.
static inline void mb_ime_field_session(id<MBImeView> v, int32_t session) {
  if (!v || v.imeFieldSession == session) return;
  v.imeFieldSession = session;
  mb_ime_forget_revision(v);
  mb_ime_let_go(v);
}

static inline BOOL mb_ime_can_become_first_responder(id<MBImeView> v) {
  return v && v.imeActive;
}

static inline void mb_ime_resign_if_idle(id<MBImeView> v) {
  if (!v || v.imeActive) return;
  v.kbShown = NO;
  mb_ime_forget_revision(v);
  if (!v.isFirstResponder) return;
  if (v.marked.location != NSNotFound) mb_ime_reset_doc(v);
  [v resignFirstResponder];
}

static inline void mb_ime_set(id<MBImeView> v, BOOL active, CGRect caret, NSString *text, NSInteger a, NSInteger b) {
  if (!v) return;
  BOOL was = v.imeActive;
  v.imeActive = active;
  v.caretRect = caret;
  // When leaving IME or activating a fresh field while marked composition is still open (e.g. Chinese Pinyin),
  // discard marked text and notify the input delegate first so UIKit finishes composition cleanly before resigning.
  NSString *t = text ?: @"";
  NSRange sel = mb_ime_clamp_sel(t, a, b);
  MBImeReset reset = v.imeReset;
  v.imeReset = MB_IME_NO_RESET;
  if (!active || !was || t.length || !v.isFirstResponder) {
    v.imeRevision = (MBImeRevision){0};
  } else if (reset != MB_IME_NO_RESET && v.doc.length) {
    v.imeRevision = (MBImeRevision){MB_IME_CLEARED, mb_now_ms(), 0};
  }
  BOOL marked = v.marked.location != NSNotFound;
  if (!marked || !active || !was || reset != MB_IME_NO_RESET) {
    if (marked || reset == MB_IME_RESET_PENDING || ![t isEqualToString:v.doc])
      mb_ime_sync(v, t, sel);
    else if (!NSEqualRanges(sel, v.sel))
      mb_ime_sync(v, nil, sel);
  }
  if (!v.imeActive || !was) v.kbShown = NO;
  if (v.imeActive && !was) [v becomeFirstResponder];
  if (!v.imeActive && (was || v.isFirstResponder)) [v resignFirstResponder];
}

// Whether the system's edit menu may offer Select (canPerformAction: select:, with a word at the caret: ios_text_doc.h's
// mb_doc_word_at): over the focused field's caret (nothing picked), where it has words, not a secret's (`secret`:
// ime_action 4), nothing being composed; as UITextField offers it. The pasteboard is never read for it.
static inline BOOL mb_ime_can_select(id<MBImeView> v, BOOL secret) {
  return v && v.imeActive && !secret && v.marked.location == NSNotFound && v.sel.length == 0 && v.doc.length > 0;
}

// What is picked in the keyboard's copy of the field moved by the view itself to `r` (Select's word), its input delegate
// told, as a selection the view moves is told to it.
static inline void mb_ime_put_sel(id<MBImeView> v, NSRange r) {
  if (!v || NSEqualRanges(v.sel, r)) return;
  mb_ime_sync(v, nil, r);
}

// Minimum height (in points) above the bottom safe area for a docked keyboard frame to count as a full on-screen
// software keyboard rather than an off-screen frame or a hardware-keyboard shortcut bar (~35-69 pt).
#define MB_IME_SOFT_KB_MIN_OVER 120.0

// Whether `kbInRoot` (in the root view's coordinates) is a docked on-screen software keyboard covering the foot of
// `rootBounds` above `safeBottom` (not empty, off-screen, beside the window, floating, or a compact shortcut bar).
static inline BOOL mb_ime_frame_covers_foot(CGRect kbInRoot, CGRect rootBounds, CGFloat safeBottom) {
  if (rootBounds.size.width <= 0.0 || rootBounds.size.height <= 0.0) return NO;
  if (CGRectIsNull(kbInRoot) || CGRectIsEmpty(kbInRoot) || CGRectIsInfinite(kbInRoot)) return NO;
  if (CGRectGetMaxX(kbInRoot) <= CGRectGetMinX(rootBounds) + 1.0 ||
      CGRectGetMinX(kbInRoot) >= CGRectGetMaxX(rootBounds) - 1.0)
    return NO;
  CGFloat foot = CGRectGetMaxY(rootBounds);
  if (CGRectGetMaxY(kbInRoot) < foot - 1.0) return NO;
  CGFloat over = foot - CGRectGetMinY(kbInRoot) - MAX(0.0, safeBottom);
  return over >= MB_IME_SOFT_KB_MIN_OVER;
}

// Record where the keyboard settled (`UIKeyboardDidShowNotification`, `UIKeyboardDidChangeFrameNotification`).
static inline void mb_ime_keyboard_settled(id<MBImeView> v, BOOL isLocal, CGRect endInRoot, CGRect rootBounds,
                                           CGFloat safeBottom) {
  if (!v || !isLocal) return;
  v.kbShown = v.imeActive && mb_ime_frame_covers_foot(endInRoot, rootBounds, safeBottom);
}

// Clear soft-keyboard shown tracking when a physical key is pressed or a hardware keyboard connects, so UIKit
// subsequently hiding the on-screen soft keyboard keeps the active field focused.
static inline void mb_ime_hardware_key_active(id<MBImeView> v) {
  if (v) v.kbShown = NO;
}

// Handle `UIKeyboardWillHideNotification`: clears `kbShown` (for local transitions) and returns YES only when a
// settled on-screen software keyboard was dismissed off the bottom of `rootBounds` by the person while no hardware
// keyboard is attached and the app is active in front with no presented controller.
static inline BOOL mb_ime_should_blur_on_keyboard_hide(id<MBImeView> v, BOOL isLocal, BOOL keyCatching, BOOL appActive,
                                                       BOOL hasPresentedController, BOOL hasHardwareKeyboard,
                                                       CGRect beginInRoot, CGRect endInRoot, CGRect rootBounds,
                                                       CGFloat safeBottom) {
  if (!v || !isLocal) return NO;
  BOOL wasShown = v.kbShown;
  v.kbShown = NO;
  if (!wasShown || !v.imeActive || keyCatching || !appActive || hasPresentedController || !v.isFirstResponder) return NO;
  if (hasHardwareKeyboard) return NO;
  if (!mb_ime_frame_covers_foot(beginInRoot, rootBounds, safeBottom)) return NO;
  if (CGRectIsNull(endInRoot) || CGRectIsInfinite(endInRoot) || CGRectEqualToRect(endInRoot, CGRectZero)) return NO;
  if (mb_ime_frame_covers_foot(endInRoot, rootBounds, safeBottom)) return NO;
  return CGRectGetMinY(endInRoot) >= CGRectGetMaxY(rootBounds) - 1.0;
}

// The soft keyboard's top in this frame of its motion, in points, by the mark held at it: `shown` where the system
// draws the mark, `sent` where it is going. Once not `moving` it is where it was sent, though put there not animated it
// may still be shown where it was. On its way it is never above where it last rested and everywhere it was sent since,
// the highest of which `*highest` keeps: the screen turned upright, the system moves the mark with the screen and away,
// both animated, and then up again to the keyboard's new height, not animated. What these come to went above the screen
// on the way (seen on iOS 27.0), and for 0.1 s the app had next to no room.
static inline double mb_ime_top_pt(double shown, double sent, BOOL moving, double *highest) {
  if (!moving || sent < *highest) *highest = sent;
  return moving && shown > *highest ? shown : *highest;
}

// Soft-keyboard overlap over the host view's bottom edge, in points, the keyboard's top at `topY`.
// - In edge-to-edge mode (`edge != 0`), the view extends all the way to the window bottom
//   (`rootHeight`), so overlap is measured directly from `rootHeight` without subtracting
//   `safeBottom` (keeping `frame_h + ime_inset() == rootHeight` across portrait and landscape).
//   `kbSaidY >= 0` guards against a stale keyboard's top by taking `MIN(kbSaidY, topY)`.
// - Outside edge-to-edge mode (`edge == 0`), the view stops above `safeBottom`, so overlap is
//   measured from `rootHeight - safeBottom`.
static inline double mb_ime_over_pt(int edge, double rootHeight, double safeBottom, double topY, double kbSaidY) {
  if (rootHeight <= 0.0) return 0.0;
  double top = edge && kbSaidY >= 0.0 && kbSaidY < topY ? kbSaidY : topY;
  double over = rootHeight - (edge ? 0.0 : safeBottom) - top;
  return over > 0.0 ? over : 0.0;
}
