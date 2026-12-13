// Where the iOS field's words are as the keyboard sees them (ios_app.m's MBView `doc`; tested on a simulator by
// scripts/test-ios-edit-menu.sh): its positions (MBPos, a UTF-16 offset) and ranges (MBRange), the UITextInput methods
// that read them alone (MB_TEXT_DOC_POSITIONS, in the @implementation of a class with an NSString `doc` and a
// tokenizer), and the word the system's edit menu's Select picks at the caret (mb_doc_word_at).
#import <UIKit/UIKit.h>

@interface MBPos : UITextPosition
@property(nonatomic) NSInteger i;
+ (instancetype)at:(NSInteger)i;
@end
@implementation MBPos
+ (instancetype)at:(NSInteger)i {
  MBPos *p = [MBPos new];
  p.i = i;
  return p;
}
@end

@interface MBRange : UITextRange
@property(nonatomic) NSInteger a, b;
+ (instancetype)from:(NSInteger)a to:(NSInteger)b;
@end
@implementation MBRange
+ (instancetype)from:(NSInteger)a to:(NSInteger)b {
  MBRange *r = [MBRange new];
  r.a = MIN(a, b);
  r.b = MAX(a, b);
  return r;
}
- (UITextPosition *)start { return [MBPos at:self.a]; }
- (UITextPosition *)end { return [MBPos at:self.b]; }
- (BOOL)isEmpty { return self.a == self.b; }
@end


// UITextInput's reading of the words and the places in them, of `self.doc` alone: the same in MBView and its tests.
#define MB_TEXT_DOC_POSITIONS                                                                                        \
  -(NSString *)textInRange : (UITextRange *)range {                                                                  \
    MBRange *r = (MBRange *)range;                                                                                   \
    NSInteger a = MAX(0, MIN(r.a, (NSInteger)self.doc.length));                                                      \
    NSInteger b = MAX(a, MIN(r.b, (NSInteger)self.doc.length));                                                      \
    return [self.doc substringWithRange:NSMakeRange(a, b - a)];                                                      \
  }                                                                                                                  \
  -(UITextPosition *)beginningOfDocument { return [MBPos at:0]; }                                                    \
  -(UITextPosition *)endOfDocument { return [MBPos at:self.doc.length]; }                                            \
  -(UITextRange *)textRangeFromPosition : (UITextPosition *)a toPosition : (UITextPosition *)b {                     \
    return [MBRange from:((MBPos *)a).i to:((MBPos *)b).i];                                                          \
  }                                                                                                                  \
  -(UITextPosition *)positionFromPosition : (UITextPosition *)p offset : (NSInteger)o {                              \
    NSInteger i = ((MBPos *)p).i + o;                                                                                \
    if (i < 0 || i > (NSInteger)self.doc.length) return nil;                                                         \
    return [MBPos at:i];                                                                                             \
  }                                                                                                                  \
  -(UITextPosition *)positionFromPosition : (UITextPosition *)p inDirection : (UITextLayoutDirection)d offset        \
      : (NSInteger)o {                                                                                               \
    NSInteger s = (d == UITextLayoutDirectionLeft || d == UITextLayoutDirectionUp) ? -o : o;                         \
    return [self positionFromPosition:p offset:s];                                                                   \
  }                                                                                                                  \
  -(NSComparisonResult)comparePosition : (UITextPosition *)a toPosition : (UITextPosition *)b {                      \
    NSInteger x = ((MBPos *)a).i, y = ((MBPos *)b).i;                                                                \
    return x < y ? NSOrderedAscending : x > y ? NSOrderedDescending : NSOrderedSame;                                 \
  }                                                                                                                  \
  -(NSInteger)offsetFromPosition : (UITextPosition *)a toPosition : (UITextPosition *)b {                            \
    return ((MBPos *)b).i - ((MBPos *)a).i;                                                                          \
  }                                                                                                                  \
  -(UITextPosition *)positionWithinRange : (UITextRange *)range farthestInDirection : (UITextLayoutDirection)d {     \
    MBRange *r = (MBRange *)range;                                                                                   \
    return [MBPos at:(d == UITextLayoutDirectionLeft || d == UITextLayoutDirectionUp) ? r.a : r.b];                  \
  }                                                                                                                  \
  -(UITextRange *)characterRangeByExtendingPosition : (UITextPosition *)p inDirection : (UITextLayoutDirection)d {   \
    NSInteger i = ((MBPos *)p).i;                                                                                    \
    return [MBRange from:i to:i];                                                                                    \
  }

// The word the system's edit menu's Select picks over a caret at UTF-16 offset `caret` of `in`'s words (UITextField's
// way): the one the caret is in or ends (its tokenizer's word backward from it), else the one it starts (forward); none
// in the middle of spaces or punctuation (no word far off is reached for), {NSNotFound, 0}. Asked of the tokenizer at
// the caret alone, never by going through the words from their start.
static inline NSRange mb_doc_word_at(id<UITextInput> in, NSUInteger caret) {
  NSRange none = NSMakeRange(NSNotFound, 0);
  id<UITextInputTokenizer> t = in.tokenizer;
  UITextPosition *p = [in positionFromPosition:in.beginningOfDocument offset:(NSInteger)caret];
  if (!t || !p) return none;
  UITextRange *r = [t rangeEnclosingPosition:p
                            withGranularity:UITextGranularityWord
                                inDirection:UITextStorageDirectionBackward];
  if (!r || r.isEmpty)
    r = [t rangeEnclosingPosition:p
                  withGranularity:UITextGranularityWord
                      inDirection:UITextStorageDirectionForward];
  if (!r || r.isEmpty) return none;
  NSInteger a = [in offsetFromPosition:in.beginningOfDocument toPosition:r.start];
  NSInteger b = [in offsetFromPosition:in.beginningOfDocument toPosition:r.end];
  if (a < 0 || b <= a) return none;
  return NSMakeRange((NSUInteger)a, (NSUInteger)(b - a));
}
