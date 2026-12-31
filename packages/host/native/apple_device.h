// The device beyond the window on macOS and iOS (packages/hostapi/src/device.pion): a key catcher's keys, the soft keyboard's
// height, the clipboard read and written (pictures as PNG), the screen kept awake, haptics. Included by mac_app.m and
// ios_app.m before their view's implementation (their mb_cb and the_view declared above it); everything here runs on
// the main thread, the app's.

#include <TargetConditionals.h>
#import <ImageIO/ImageIO.h>
#include "key_physical.h"

void mb_host_request_frame(void);

// ---- a key catcher (@hostapi.key_catch) ----

#if TARGET_OS_IPHONE
// the focus is a key catcher's: the view's keys are its (catch_press below), its input method has no text of its own
static int key_catching;
// …which asks for the keys as the keyboard has them, and those told down (ios_key_physical.h)
static BOOL ios_key_physical;
static NSMutableSet<NSNumber *> *ios_phys_told;

void mb_host_key_catch(int32_t on) {
  key_catching = (on & ~MB_KEY_CATCH_PHYSICAL) != 0;
  ios_key_physical = (on & MB_KEY_CATCH_PHYSICAL) != 0;
  // (the app let go of what its catcher held as the keyboard left it)
  if (!ios_key_physical) [ios_phys_told removeAllObjects];
}
#else
// per-window on macOS so multi-window redraws never clobber another window's key catcher (0 off, 1 terminal, 2 screen)
void mb_host_key_catch(int32_t on) {
  the_view.keyCatching = on & ~MB_KEY_CATCH_PHYSICAL;
  the_view.keyPhysical = (on & MB_KEY_CATCH_PHYSICAL) != 0;
  // (the app let go of what its catcher held as the keyboard left it)
  if (the_view && !the_view.keyPhysical) [win_slot_of(the_view.wid).physHeld removeAllObjects];
}
#endif

// The framework's modifiers (packages/ui/src/desktop.pion: Shift 1, Ctrl 2, Alt 4, ⌘ 8) and a key's code for the catcher, by
// the keyboard's own (HID usage on iOS, the virtual key code on macOS: kVK_*): the named keys; a character with
// Ctrl, Alt or ⌘ held as its key (1000 + it, lower case). 0: not the catcher's as a key (text, through the input
// method).
static int catch_code(int named, NSString *chars, int mods) {
  if (named) return named;
  if (!(mods & (2 | 4 | 8)) || chars.length != 1) return 0;
  unichar c = [chars.lowercaseString characterAtIndex:0];
  return c >= 32 && c < 0xF700 ? 1000 + c : 0;
}

#if TARGET_OS_IPHONE

static int ios_named_key_code(UIKeyboardHIDUsage keyCode) {
  switch (keyCode) {
    case UIKeyboardHIDUsageKeyboardDeleteOrBackspace: return 1;
    case UIKeyboardHIDUsageKeyboardDeleteForward: return 2;
    case UIKeyboardHIDUsageKeyboardLeftArrow: return 3;
    case UIKeyboardHIDUsageKeyboardRightArrow: return 4;
    case UIKeyboardHIDUsageKeyboardUpArrow: return 5;
    case UIKeyboardHIDUsageKeyboardDownArrow: return 6;
    case UIKeyboardHIDUsageKeyboardReturnOrEnter:
    case UIKeyboardHIDUsageKeypadEnter: return 7;
    case UIKeyboardHIDUsageKeyboardHome: return 8;
    case UIKeyboardHIDUsageKeyboardEnd: return 9;
    case UIKeyboardHIDUsageKeyboardPageUp: return 15;
    case UIKeyboardHIDUsageKeyboardPageDown: return 16;
    case UIKeyboardHIDUsageKeyboardEscape: return 17;
    case UIKeyboardHIDUsageKeyboardTab: return 18;
    case UIKeyboardHIDUsageKeyboardInsert: return 41;
    case UIKeyboardHIDUsageKeyboardF1: return 42;
    case UIKeyboardHIDUsageKeyboardF2: return 43;
    case UIKeyboardHIDUsageKeyboardF3: return 44;
    case UIKeyboardHIDUsageKeyboardF4: return 45;
    case UIKeyboardHIDUsageKeyboardF5: return 46;
    case UIKeyboardHIDUsageKeyboardF6: return 47;
    case UIKeyboardHIDUsageKeyboardF7: return 48;
    case UIKeyboardHIDUsageKeyboardF8: return 49;
    case UIKeyboardHIDUsageKeyboardF9: return 50;
    case UIKeyboardHIDUsageKeyboardF10: return 51;
    case UIKeyboardHIDUsageKeyboardF11: return 52;
    case UIKeyboardHIDUsageKeyboardF12: return 53;
    case UIKeyboardHIDUsageKeyboardApplication: return 54;
    case UIKeyboardHIDUsageKeyboardSpacebar: return 1032;
    default: return 0;
  }
}

static int ios_key_up_code(UIKey *key) {
  if (!key) return 0;
  if (key.keyCode >= UIKeyboardHIDUsageKeyboardLeftControl && key.keyCode <= UIKeyboardHIDUsageKeyboardRightGUI)
    return 0;
  int named = ios_named_key_code(key.keyCode);
  if (named) return named;
  NSString *chars = key.charactersIgnoringModifiers.lowercaseString;
  if (chars.length == 1) {
    unichar c = [chars characterAtIndex:0];
    if (c >= 32 && c != 0x7F && c < 0xF700) return 1000 + c;
  }
  return 0;
}

static int catch_press_code(UIPress *p, int *out_mods) {
  UIKeyModifierFlags m = p.key.modifierFlags;
  int mods = ((m & UIKeyModifierShift) ? 1 : 0) | ((m & UIKeyModifierControl) ? 2 : 0) |
             ((m & UIKeyModifierAlternate) ? 4 : 0) | ((m & UIKeyModifierCommand) ? 8 : 0);
  if (out_mods) *out_mods = mods;
  int named = ios_named_key_code(p.key.keyCode);
  return catch_code(named, p.key.charactersIgnoringModifiers, mods);
}

#else

// Physical ANSI fallback for shortcuts pressed under non-Latin IMEs (e.g. Chinese Pinyin turning '[' into '【').
static int mac_ansi_char(unsigned short keyCode) {
  switch (keyCode) {
    case 0: return 'a'; case 1: return 's'; case 2: return 'd'; case 3: return 'f';
    case 4: return 'h'; case 5: return 'g'; case 6: return 'z'; case 7: return 'x';
    case 8: return 'c'; case 9: return 'v'; case 11: return 'b'; case 12: return 'q';
    case 13: return 'w'; case 14: return 'e'; case 15: return 'r'; case 16: return 'y';
    case 17: return 't'; case 18: return '1'; case 19: return '2'; case 20: return '3';
    case 21: return '4'; case 22: return '6'; case 23: return '5'; case 24: return '=';
    case 25: return '9'; case 26: return '7'; case 27: return '-'; case 28: return '8';
    case 29: return '0'; case 30: return ']'; case 31: return 'o'; case 32: return 'u';
    case 33: return '['; case 34: return 'i'; case 35: return 'p'; case 37: return 'l';
    case 38: return 'j'; case 39: return '\''; case 40: return 'k'; case 41: return ';';
    case 42: return '\\'; case 43: return ','; case 44: return '/'; case 45: return 'n';
    case 46: return 'm'; case 47: return '.'; case 50: return '`';
    default: return 0;
  }
}

static int mac_named_key_code(unsigned short keyCode) {
  switch (keyCode) {
    case 51: return 1;            // Delete (Backspace)
    case 117: return 2;           // Forward Delete
    case 123: return 3;
    case 124: return 4;
    case 126: return 5;
    case 125: return 6;
    case 36: case 76: return 7;   // Return, Enter
    case 115: return 8;           // Home
    case 119: return 9;           // End
    case 116: return 15;          // Page Up
    case 121: return 16;          // Page Down
    case 53: return 17;           // Escape
    case 48: return 18;           // Tab
    case 114: return 41;          // Help / Insert
    case 122: return 42;          // F1
    case 120: return 43;          // F2
    case 99: return 44;           // F3
    case 118: return 45;          // F4
    case 96: return 46;           // F5
    case 97: return 47;           // F6
    case 98: return 48;           // F7
    case 100: return 49;          // F8
    case 101: return 50;          // F9
    case 109: return 51;          // F10
    case 103: return 52;          // F11
    case 111: return 53;          // F12
    case 110: return 54;          // ContextMenu (kVK_ContextualMenu)
    case 49: return 1032;         // Space
    default: return 0;
  }
}

static int catch_key_down_code(NSEvent *e, int *out_mods) {
  NSEventModifierFlags m = e.modifierFlags;
  int mods = ((m & NSEventModifierFlagShift) ? 1 : 0) | ((m & NSEventModifierFlagControl) ? 2 : 0) |
             ((m & NSEventModifierFlagOption) ? 4 : 0) | ((m & NSEventModifierFlagCommand) ? 8 : 0);
  if (out_mods) *out_mods = mods;
  // ⌘Q quits the app
  if ((m & NSEventModifierFlagCommand) && [e.charactersIgnoringModifiers.lowercaseString isEqualToString:@"q"]) return 0;
  int named = mac_named_key_code(e.keyCode);
  int code = catch_code(named, e.charactersIgnoringModifiers, mods);
  if (!named && (mods & (2 | 4 | 8)) && (code < 1032 || code >= 1127)) {
    int ansi = mac_ansi_char(e.keyCode);
    if (ansi) code = 1000 + ansi;
  }
  return code;
}

#endif

// ---- the soft keyboard ----

// How far the keyboard reaches over the view's foot, in points, where it is on the screen now
// (ios_app.m's ime_over: measured from the window bottom in edge-to-edge mode, or past safeAreaInsets.bottom
// otherwise; its motion followed frame by frame).
double mb_host_ime_inset(void) {
#if TARGET_OS_IPHONE
  return ime_over();
#else
  return 0;
#endif
}

// No system here says a copy itself.
int32_t mb_host_copy_shown(void) { return 0; }

// ---- the clipboard read ----

enum { CLIP_NONE = 0, CLIP_PNG = 1, CLIP_TOO_LARGE = 2, CLIP_UNREADABLE = 3 };
// Pictures pasted as attachments have the same bound as copied files; transports check their own when sending.
static const NSUInteger clip_png_max = 1u << 30, clip_source_max = 32u << 20, clip_file_max = 1u << 30;
static const double clip_pixels_max = 16.0 * 1024 * 1024;
static NSMutableDictionary<NSNumber *, NSDictionary *> *clip_reads;
static int32_t clip_next = 1;

static BOOL clip_is_png(NSData *d) {
  static const unsigned char sig[8] = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
  return d.length >= 8 && memcmp(d.bytes, sig, 8) == 0;
}

// A picture's bytes (another kind than PNG) as PNG, within the bounds.
static int clip_make_png(NSData *src, NSData **out) {
  if (src.length == 0) return CLIP_UNREADABLE;
  if (clip_is_png(src)) {
    if (src.length > clip_png_max) return CLIP_TOO_LARGE;
    *out = src;
    return CLIP_PNG;
  }
  if (src.length > clip_source_max) return CLIP_TOO_LARGE;
  CGImageSourceRef s = CGImageSourceCreateWithData((__bridge CFDataRef)src, NULL);
  if (!s) return CLIP_UNREADABLE;
  int kind = CLIP_UNREADABLE;
  NSDictionary *props = CFBridgingRelease(CGImageSourceCopyPropertiesAtIndex(s, 0, NULL));
  double w = [props[(__bridge NSString *)kCGImagePropertyPixelWidth] doubleValue];
  double h = [props[(__bridge NSString *)kCGImagePropertyPixelHeight] doubleValue];
  if (w <= 0 || h <= 0) {
    kind = CLIP_UNREADABLE;
  } else if (w * h > clip_pixels_max) {
    kind = CLIP_TOO_LARGE;
  } else {
    CGImageRef img = CGImageSourceCreateImageAtIndex(s, 0, NULL);
    if (img) {
      NSMutableData *png = [NSMutableData data];
      CGImageDestinationRef d = CGImageDestinationCreateWithData((__bridge CFMutableDataRef)png, CFSTR("public.png"), 1, NULL);
      if (d) {
        CGImageDestinationAddImage(d, img, NULL);
        if (CGImageDestinationFinalize(d)) {
          if (png.length > clip_png_max) {
            kind = CLIP_TOO_LARGE;
          } else {
            kind = CLIP_PNG;
            *out = png;
          }
        }
        CFRelease(d);
      }
      CGImageRelease(img);
    }
  }
  CFRelease(s);
  return kind;
}

// The clipboard's HTML as its bytes say it: UTF-8, or UTF-16 with its mark (some programs'); nil where it is neither,
// or past clip_source_max. Never cleaned: the app's to read. (A NUL some programs end it with is not of it.)
static NSString *clip_html_of(NSData *d) {
  const unsigned char *b = d.bytes;
  NSUInteger n = d.length;
  if (n == 0 || n > clip_source_max) return nil;
  if (n >= 2 && ((b[0] == 0xFF && b[1] == 0xFE) || (b[0] == 0xFE && b[1] == 0xFF))) {
    NSStringEncoding enc = b[0] == 0xFF ? NSUTF16LittleEndianStringEncoding : NSUTF16BigEndianStringEncoding;
    n -= n % 2;
    while (n >= 4 && !b[n - 1] && !b[n - 2]) n -= 2;
    return [[NSString alloc] initWithBytes:b + 2 length:n - 2 encoding:enc];
  }
  NSUInteger from = n >= 3 && b[0] == 0xEF && b[1] == 0xBB && b[2] == 0xBF ? 3 : 0;
  while (n > from && !b[n - 1]) n--;
  return [[NSString alloc] initWithBytes:b + from length:n - from encoding:NSUTF8StringEncoding];
}

static int32_t clip_read_finish(NSString *text, NSData *html, NSData *pic, NSArray<NSURL *> *urls) {
  if (!clip_reads) clip_reads = [NSMutableDictionary new];
  int32_t id = clip_next++;
  clip_reads[@(id)] = @{@"state" : @0};
  NSString *textCopy = text ?: @"";
  NSArray<NSURL *> *urlsCopy = urls ?: @[];
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    NSString *page = clip_html_of(html);
    NSData *png = nil;
    int kind = pic ? clip_make_png(pic, &png) : CLIP_NONE;
    // each file read whole (one unreadable or past clip_file_max left out), a folder by its path alone
    NSMutableArray *names = [NSMutableArray new], *datas = [NSMutableArray new], *folders = [NSMutableArray new];
    for (NSURL *u in urlsCopy) {
      NSNumber *dir = nil;
      [u getResourceValue:&dir forKey:NSURLIsDirectoryKey error:nil];
      if (dir.boolValue) {
        if (u.path.length) [folders addObject:u.path];
        continue;
      }
      NSData *d = [NSData dataWithContentsOfURL:u options:NSDataReadingMappedIfSafe error:nil];
      if (!d || d.length > clip_file_max) continue;
      [names addObject:u.lastPathComponent ?: @"file"];
      [datas addObject:d];
    }
    dispatch_async(dispatch_get_main_queue(), ^{
      if (!clip_reads[@(id)]) return;
      clip_reads[@(id)] = @{
        @"state" : @1,
        @"text" : textCopy,
        @"html" : page ?: @"",
        @"picture" : @(kind),
        @"png" : png ?: [NSData data],
        @"names" : names,
        @"datas" : datas,
        @"folders" : folders,
      };
      mb_host_outside(MB_OUTSIDE_CLIP, id, 1);
      mb_host_request_frame();
    });
  });
  return id;
}

// The pasteboard read now (its words, its HTML's bytes, its picture's bytes as they are there, its files' URLs), the picture made a PNG
// and the files read off the main thread, then told (MB_OUTSIDE_CLIP).
#if TARGET_OS_IPHONE
static int32_t clip_read_of(UIPasteboard *pb) {
#else
static int32_t clip_read_of(NSPasteboard *pb) {
#endif
#if TARGET_OS_IPHONE
  NSString *text = pb.hasStrings ? (pb.string ?: @"") : @"";
  NSData *html = [pb containsPasteboardTypes:@[ @"public.html" ]] ? [pb dataForPasteboardType:@"public.html"] : nil;
  NSData *pic = nil;
  if (pb.hasImages) {
    pic = [pb dataForPasteboardType:@"public.png"];
    if (!pic) {
      UIImage *im = pb.image;
      pic = im ? UIImagePNGRepresentation(im) : [NSData data];
    }
  }
  NSArray<NSURL *> *urls = @[];
#else
  NSString *text = [pb stringForType:NSPasteboardTypeString] ?: @"";
  NSData *html = [pb dataForType:NSPasteboardTypeHTML];
  // files (copied in Finder, or by an app that copies a picture as its file): those, not the icon Finder puts beside
  NSArray<NSURL *> *urls = [pb readObjectsForClasses:@[ NSURL.class ]
                                             options:@{NSPasteboardURLReadingFileURLsOnlyKey : @YES}] ?: @[];
  NSData *pic = nil;
  if (urls.count == 0) {
    pic = [pb dataForType:NSPasteboardTypePNG];
    if (!pic) pic = [pb dataForType:NSPasteboardTypeTIFF];
    // a picture of another kind (JPEG, HEIC, GIF…): its bytes as they are, made a PNG below
    if (!pic) {
      NSPasteboardType kind = [pb availableTypeFromArray:NSImage.imageTypes];
      if (kind) pic = [pb dataForType:kind] ?: [NSData data];
    }
  }
#endif
  return clip_read_finish(text, html, pic, urls);
}

int32_t mb_host_clip_read(void) {
#if TARGET_OS_IPHONE
  MBIosPasteboardWrite *pending = nil;
  if ([mb_ios_pasteboard_shared() copyPendingWrite:&pending]) {
    return clip_read_finish(mb_ios_pasteboard_shadow_strings(pending), mb_ios_pasteboard_shadow_html_data(pending),
                            mb_ios_pasteboard_shadow_image_data(pending), @[]);
  }
  return clip_read_of(UIPasteboard.generalPasteboard);
#else
  return clip_read_of(NSPasteboard.generalPasteboard);
#endif
}

int32_t mb_host_clip_state(int32_t id) {
  NSDictionary *r = clip_reads[@(id)];
  return r ? [r[@"state"] intValue] : -1;
}

int32_t mb_host_clip_picture(int32_t id) { return [clip_reads[@(id)][@"picture"] intValue]; }

moonbit_string_t mb_host_clip_text(int32_t id) { return mb_string_from_ns(clip_reads[@(id)][@"text"] ?: @""); }

moonbit_string_t mb_host_clip_html(int32_t id) { return mb_string_from_ns(clip_reads[@(id)][@"html"] ?: @""); }

moonbit_bytes_t mb_host_clip_png(int32_t id) {
  NSData *d = clip_reads[@(id)][@"png"];
  moonbit_bytes_t out = moonbit_make_bytes((int32_t)d.length, 0);
  if (d.length) memcpy(out, d.bytes, d.length);
  return out;
}

int32_t mb_host_clip_files(int32_t id) { return (int32_t)[clip_reads[@(id)][@"names"] count]; }

moonbit_string_t mb_host_clip_file_name(int32_t id, int32_t i) {
  NSArray *names = clip_reads[@(id)][@"names"];
  return mb_string_from_ns(i >= 0 && i < (int32_t)names.count ? names[i] : @"");
}

// The path of the read's folder `i`, "" past the last.
moonbit_string_t mb_host_clip_folder(int32_t id, int32_t i) {
  NSArray *folders = clip_reads[@(id)][@"folders"];
  return mb_string_from_ns(i >= 0 && i < (int32_t)folders.count ? folders[i] : @"");
}

moonbit_bytes_t mb_host_clip_file(int32_t id, int32_t i) {
  NSArray *datas = clip_reads[@(id)][@"datas"];
  NSData *d = i >= 0 && i < (int32_t)datas.count ? datas[i] : nil;
  moonbit_bytes_t out = moonbit_make_bytes((int32_t)d.length, 0);
  if (d.length) memcpy(out, d.bytes, d.length);
  return out;
}

void mb_host_clip_end(int32_t id) { [clip_reads removeObjectForKey:@(id)]; }

// ---- the clipboard written: words, or a PNG (the label is Android's; the pasteboard has none) ----

void mb_host_clip_set(moonbit_string_t text, moonbit_bytes_t png, moonbit_string_t label) {
  (void)label;
  int32_t n = png ? Moonbit_array_length(png) : 0;
#if TARGET_OS_IPHONE
  MBIosPasteboardWrite *w = nil;
  if (n > 0) {
    w = mb_ios_pasteboard_write_png_item([NSData dataWithBytes:png length:(NSUInteger)n]);
  } else if (text) {
    w = mb_ios_pasteboard_write_string(mb_ns_from_string(text));
  }
  (void)[mb_ios_pasteboard_shared() enqueue:w reqId:0];
#else
  NSPasteboard *pb = NSPasteboard.generalPasteboard;
  [pb clearContents];
  if (n > 0) {
    NSData *d = [NSData dataWithBytes:png length:n];
    [pb setData:d forType:NSPasteboardTypePNG];
    // (and as TIFF, for apps that read only that)
    NSBitmapImageRep *rep = [NSBitmapImageRep imageRepWithData:d];
    NSData *tiff = rep.TIFFRepresentation;
    if (tiff) [pb setData:tiff forType:NSPasteboardTypeTIFF];
  } else {
    [pb setString:mb_ns_from_string(text) forType:NSPasteboardTypeString];
  }
#endif
}

// ---- awake, haptics ----

#if !TARGET_OS_IPHONE
static id<NSObject> awake_activity;
#endif

void mb_host_keep_awake(int32_t on) {
#if TARGET_OS_IPHONE
  UIApplication.sharedApplication.idleTimerDisabled = on ? YES : NO;
#else
  // the display kept from sleeping while idle (as IOPMAssertion's PreventUserIdleDisplaySleep), until let go
  if (on && !awake_activity) {
    awake_activity = [NSProcessInfo.processInfo beginActivityWithOptions:NSActivityIdleDisplaySleepDisabled | NSActivityUserInitiated
                                                                  reason:@"the app asked to keep the screen on"];
  } else if (!on && awake_activity) {
    [NSProcessInfo.processInfo endActivity:awake_activity];
    awake_activity = nil;
  }
#endif
}

// device.pion's haptic_*: long press, context click, a handle moved, confirm, reject, a key tapped, soft, heavy.
// the input method's action for the field about to type (hostapi ime_action: 0 none, 1 search, 2 an address's, 3 a number's, 4 a secret's, 5 an email address's, 6 words taken as typed, 7 a number with a fraction's: the decimal pad, 8 a document's whose paste takes HTML: the keyboard as 0's): iOS's keyboard and return key
// (ios_app.m returnKeyType), the keyboard told again as it changes; on a Mac whether a paste takes HTML alone, each
// window's own (as its key catcher)
enum { IME_ACTION_RICH = 8 };
#if TARGET_OS_IPHONE
static int32_t ime_action_kind;
// the kind the keyboard is asked for: a document's is a plain field's
static int32_t ime_keyboard_kind(void) { return ime_action_kind == IME_ACTION_RICH ? 0 : ime_action_kind; }
void mb_host_ime_action(int32_t kind) {
  // (said before every set_ime, each frame a field is focused: only a change of the keyboard reloads it)
  int32_t was = ime_keyboard_kind();
  ime_action_kind = kind;
  if (ime_keyboard_kind() == was) return;
#if TARGET_OS_IOS
  dispatch_async(dispatch_get_main_queue(), ^{
    // (ios_app.m's view, declared before it includes this)
    if (the_view && the_view.isFirstResponder) [the_view reloadInputViews];
  });
#endif
}
#else
void mb_host_ime_action(int32_t kind) { the_view.pasteTakesHtml = kind == IME_ACTION_RICH; }
#endif

#if TARGET_OS_IPHONE
static UIImpactFeedbackGenerator *haptic_impact[5];
static UISelectionFeedbackGenerator *haptic_selection;
static UINotificationFeedbackGenerator *haptic_notification;

static void ios_haptic_clear(void) {
  for (int i = 0; i < 5; i++) haptic_impact[i] = nil;
  haptic_selection = nil;
  haptic_notification = nil;
}

static UIImpactFeedbackGenerator *ios_haptic_impact_for(int slot, UIImpactFeedbackStyle style) {
  UIImpactFeedbackGenerator *g = haptic_impact[slot];
  if (!g) {
    g = [[UIImpactFeedbackGenerator alloc] initWithStyle:style];
    haptic_impact[slot] = g;
  }
  return g;
}
#endif

void mb_host_haptic(int32_t kind) {
#if TARGET_OS_IPHONE
  if (kind < 0 || kind > 7) return;
  if (![NSThread isMainThread]) {
    dispatch_async(dispatch_get_main_queue(), ^{ mb_host_haptic(kind); });
    return;
  }
  switch (kind) {
    case 0: [ios_haptic_impact_for(0, UIImpactFeedbackStyleMedium) impactOccurred]; break;
    case 1: [ios_haptic_impact_for(1, UIImpactFeedbackStyleRigid) impactOccurred]; break;
    case 2:
      if (!haptic_selection) haptic_selection = [UISelectionFeedbackGenerator new];
      [haptic_selection selectionChanged];
      break;
    case 3:
      if (!haptic_notification) haptic_notification = [UINotificationFeedbackGenerator new];
      [haptic_notification notificationOccurred:UINotificationFeedbackTypeSuccess];
      break;
    case 4:
      if (!haptic_notification) haptic_notification = [UINotificationFeedbackGenerator new];
      [haptic_notification notificationOccurred:UINotificationFeedbackTypeError];
      break;
    case 5: [ios_haptic_impact_for(2, UIImpactFeedbackStyleLight) impactOccurred]; break;
    case 6: [ios_haptic_impact_for(3, UIImpactFeedbackStyleSoft) impactOccurred]; break;
    case 7: [ios_haptic_impact_for(4, UIImpactFeedbackStyleHeavy) impactOccurred]; break;
    default: break;
  }
#else
  // a Force Touch trackpad's (nothing without one)
  NSHapticFeedbackPattern p = kind == 2 ? NSHapticFeedbackPatternAlignment
                              : (kind == 0 || kind == 3 || kind == 7) ? NSHapticFeedbackPatternLevelChange
                                                                      : NSHapticFeedbackPatternGeneric;
  if (kind < 0 || kind > 7) return;
  [NSHapticFeedbackManager.defaultPerformer performFeedbackPattern:p performanceTime:NSHapticFeedbackPerformanceTimeNow];
#endif
}

// An app's own native calls (packages/hostapi/src/native.pion): handler registry and unsolicited push.
#include "apple_native.h"

// ---- the device slowed for its heat (@hostapi.thermal_throttled) ----

// NSProcessInfo's thermal state serious or critical (the system slowing the CPU and GPU, Apple's own apps dropping
// effects): glass drawn solid till it cools (packages/ui/src/glass.pion: its blur's copies and passes let go, apple_render.m then
// drawing a frame straight into its drawable). Low Power Mode is not taken as it: a person's choice of battery, not the
// device's heat, and macOS and iOS both say this one. Kept as the system tells it (its notification, on whatever thread
// it posts from), a frame asked as it changes; read once as the first frame asks.
static int thermal_now = -1;

static int thermal_hot(void) {
  NSProcessInfoThermalState t = [NSProcessInfo processInfo].thermalState;
  return t == NSProcessInfoThermalStateSerious || t == NSProcessInfoThermalStateCritical;
}

int32_t mb_host_thermal_cause(void) {
  if (thermal_now < 0) {
    thermal_now = thermal_hot();
    [[NSNotificationCenter defaultCenter] addObserverForName:NSProcessInfoThermalStateDidChangeNotification
                                                      object:nil
                                                       queue:[NSOperationQueue mainQueue]
                                                  usingBlock:^(NSNotification *n) {
                                                    (void)n;
                                                    int hot = thermal_hot();
                                                    if (hot == thermal_now) return;
                                                    thermal_now = hot;
                                                    mb_host_request_frame();
                                                  }];
  }
  return (thermal_now > 0 ? 1 : 0) | (mb_render_gpu_unhealthy() ? 8 : 0);
}

int32_t mb_host_thermal_throttled(void) { return mb_host_thermal_cause() != 0 ? 1 : 0; }
