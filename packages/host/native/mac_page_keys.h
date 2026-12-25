// The app's window-wide keys while a web page has the keyboard (@ui.set_window_key_handler): the app is asked before the
// page, once for a press. A key it takes the page hears nothing of; any other is the page's as ever.
//
// Where AppKit asks first depends on the key: one with ⌘ or ⌃, an arrow or a function key goes to the key window's
// performKeyEquivalent: (its views next, WKWebView sending the key to its page from there, the menu bar last); Escape
// comes by the window's sendEvent: alone. So both ask here, MBWindow's and MBPanel's. A key asked about is marked: what
// the page leaves WebKit sends through the app again, the same event, past the window, the menu (mac_menu_keys.h) and,
// up the responder chain, the canvas, none of which asks a second time.
//
// What a page has no use for (@ui.set_window_key_left_handler): WebKit gives back to the canvas under it the arrows, the
// letters and ⌃ with one; the ui asks of those as of any key of the canvas. Any other it asks about first by its editing
// command ("noop:", "cancelOperation:"), sent up from the page, and the canvas, taking every command quietly, makes it
// WebKit's end of the key. While the app wants what is left the canvas says it has no use for it: WebKit sends the key
// through the app again, and met here it goes to the app and no further, as it went no further before.
//
// Included by mac_app.m after MBView and the windows of the run.

// The web view the window's keyboard is in, nil where it is in none. (Its class by name: this file asks nothing of
// WebKit, loaded or not.)
static NSView *mac_page_with_keys(NSWindow *w) {
  Class web = objc_getClass("WKWebView");
  NSResponder *r = w.firstResponder;
  if (!web || ![r isKindOfClass:NSView.class]) return nil;
  for (NSView *v = (NSView *)r; v; v = v.superview)
    if ([v isKindOfClass:web]) return v;
  return nil;
}

// Whether an input method is composing in a page. WKWebView answers hasMarkedText only later, by a block, so what the
// input method tells it is noted as it passes: marked text set, taken away, or replaced by what was chosen.
static char mac_page_marked;
static void mac_page_mark(id page, BOOL on) {
  objc_setAssociatedObject(page, &mac_page_marked, on ? @YES : nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
static void mac_page_watch_marked(Class web) {
  static BOOL watched;
  if (watched) return;
  watched = YES;
  Class up = class_getSuperclass(web);
  SEL set = @selector(setMarkedText:selectedRange:replacementRange:), un = @selector(unmarkText),
      in = @selector(insertText:replacementRange:);
  Method ms = class_getInstanceMethod(web, set), mu = class_getInstanceMethod(web, un),
         mi = class_getInstanceMethod(web, in);
  if (!ms || !mu || !mi || ms == class_getInstanceMethod(up, set) || mu == class_getInstanceMethod(up, un) ||
      mi == class_getInstanceMethod(up, in))
    return;
  void (*was_set)(id, SEL, id, NSRange, NSRange) = (void *)method_getImplementation(ms);
  void (*was_un)(id, SEL) = (void *)method_getImplementation(mu);
  void (*was_in)(id, SEL, id, NSRange) = (void *)method_getImplementation(mi);
  method_setImplementation(ms, imp_implementationWithBlock(^(id page, id text, NSRange sel, NSRange to) {
    mac_page_mark(page, [text length] > 0);
    was_set(page, set, text, sel, to);
  }));
  method_setImplementation(mu, imp_implementationWithBlock(^(id page) {
    mac_page_mark(page, NO);
    was_un(page, un);
  }));
  method_setImplementation(mi, imp_implementationWithBlock(^(id page, id text, NSRange to) {
    mac_page_mark(page, NO);
    was_in(page, in, text, to);
  }));
}
static BOOL mac_page_composing(NSView *page) {
  if (!objc_getAssociatedObject(page, &mac_page_marked)) return NO;
  // (a composition the page itself ended, its field gone, may pass by none of the three: the page is asked, for the
  // next key)
  SEL ask = NSSelectorFromString(@"hasMarkedTextWithCompletionHandler:");
  if ([page respondsToSelector:ask]) {
    __weak NSView *weak = page;
    void (^told)(BOOL) = ^(BOOL marked) {
      NSView *p = weak;
      if (p && !marked) mac_page_mark(p, NO);
    };
    ((void (*)(id, SEL, id))objc_msgSend)(page, ask, told);
  }
  return YES;
}

// The app's code of a key it is asked about before a page, 0 for one that is the page's alone: with ⌘ or ⌃ any key, else
// Escape, the arrows, Home, End, Page Up, Page Down and F1 to F12. Typing is the page's, what ⌥ types with it.
static int mac_page_key_code(NSEvent *e, NSEventModifierFlags m) {
  int named = mac_named_key_code(e.keyCode);
  if (m & (NSEventModifierFlagCommand | NSEventModifierFlagControl)) return named ? named : mac_char_key_code(e, m);
  return (named >= 3 && named <= 6) || named == 8 || named == 9 || (named >= 15 && named <= 17) ||
                 (named >= 42 && named <= 53)
             ? named
             : 0;
}

// (the keys the app took from a page that are still down: their release is not the page's either)
static NSMutableIndexSet *mac_page_taken;

static int mac_key_mods(NSEventModifierFlags m) {
  return ((m & NSEventModifierFlagShift) ? 1 : 0) | ((m & NSEventModifierFlagControl) ? 2 : 0) |
         ((m & NSEventModifierFlagOption) ? 4 : 0) | ((m & NSEventModifierFlagCommand) ? 8 : 0);
}

// Whether the command of a key a page has no use for is refused, so WebKit gives the key back: where the app asked for
// what is left. (Noted until the key is met again.)
static BOOL mac_page_refuse(MBView *v) {
  if (embed_mode || !window_key || !mac_page_with_keys(v.window)) return NO;
  BOOL wanted = NO;
  IN_EXPLICIT_WINDOW(view_wid(v), wanted = window_key(wid_, 0, MB_KEY_LEFT_OVER) != 0);
  if (wanted) mac_page_refused = YES;
  return wanted;
}

// Whether key `e`, handed to the canvas, is one typed in a page: the app is not asked about it, before or after.
static BOOL mac_page_typed(NSWindow *w, NSEvent *e) {
  return mac_page_with_keys(w) && !mac_page_key_code(e, mac_key_flags(e));
}

// Whether key `e` comes by this way (`by_window`: the window's sendEvent:, else its performKeyEquivalent:) again, so sent
// back by WebKit: AppKit takes a key each way once at most, the window's last.
static char mac_page_met_key;
static BOOL mac_page_met(NSEvent *e, BOOL by_window) {
  int met = [objc_getAssociatedObject(e, &mac_page_met_key) intValue];
  objc_setAssociatedObject(e, &mac_page_met_key, @(met | (by_window ? 2 : 1)), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
  return (met & 2) || (met && !by_window);
}

// The key a page gave back after its command was refused: the app is asked, last of all.
static void mac_page_key_left(NSView *page, int wid, NSEvent *e) {
  NSEventModifierFlags m = mac_key_flags(e);
  int code = mac_page_key_code(e, m);
  if (!code || !mac_key_offered(e) || mac_page_composing(page)) return;
  IN_EXPLICIT_WINDOW(wid, window_key(wid_, code, mac_key_mods(m) | MB_KEY_LEFT_OVER));
}

// A key pressed or let go in window `w`, before anything else in it: whether it goes no further.
static BOOL mac_page_key_first(NSWindow *w, NSEvent *e, BOOL by_window) {
  if (e.type == NSEventTypeKeyUp) {
    if (![mac_page_taken containsIndex:e.keyCode]) return NO;
    [mac_page_taken removeIndex:e.keyCode];
    return mac_page_with_keys(w) != nil;
  }
  if (e.type != NSEventTypeKeyDown || embed_mode || !window_key || !w.isKeyWindow) return NO;
  NSView *page = mac_page_with_keys(w);
  int wid = page ? win_of(w) : -1;
  if (wid >= 0 && mac_page_met(e, by_window) && mac_page_refused) {
    mac_page_refused = NO;
    mac_page_key_left(page, wid, e);
    return YES;
  }
  if (wid < 0) mac_page_refused = NO;
  if (mac_key_offered(e)) return NO;
  [mac_page_taken removeIndex:e.keyCode];
  if (wid < 0) return NO;
  mac_page_watch_marked(objc_getClass("WKWebView"));
  NSEventModifierFlags m = mac_key_flags(e);
  NSString *c = e.charactersIgnoringModifiers.lowercaseString;
  int code = mac_page_key_code(e, m);
  if (!code || mac_system_key(m, c) || mac_cycle_key(m, e.keyCode, c)) return NO;
  // (an input method composing keeps its keys, all but a ⌘ character, as over a field of the canvas)
  if (!((m & NSEventModifierFlagCommand) && code >= 1000) && mac_page_composing(page)) return NO;
  mac_key_offer(e);
  int mods = mac_key_mods(m);
  BOOL taken = NO;
  IN_EXPLICIT_WINDOW(wid, taken = window_key(wid_, code, mods) != 0);
  if (!taken) return NO;
  if (!mac_page_taken) mac_page_taken = [NSMutableIndexSet new];
  [mac_page_taken addIndex:e.keyCode];
  return YES;
}
