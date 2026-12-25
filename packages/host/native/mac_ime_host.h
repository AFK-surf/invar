// Only the key window's first responder owns the input context. Other views
// still track their own field state as their windows draw.
static BOOL mac_ime_owns_context(MBView *v) {
  return v.window.isKeyWindow && v.window.firstResponder == v;
}

void mb_host_ime_let_go(void) {
  MBView *v = the_view;
  [v clearMarkedState];
  // A voice IME may keep revising committed words with no visible preedit.
  if (mac_ime_owns_context(v)) [v.inputContext discardMarkedText];
}

void mb_host_ime_field_session(int32_t session) {
  MBView *v = the_view;
  if (!v || v.imeFieldSession == session) return;
  v.imeFieldSession = session;
  v.imeFocusRecoveryPending = session > 0;
  mb_host_ime_let_go();
  if (mac_ime_owns_context(v)) [v.inputContext invalidateCharacterCoordinates];
}

void mb_host_set_ime(int32_t active, double x, double y, double w, double h, moonbit_string_t text,
                     int32_t a, int32_t b) {
  MBView *v = the_view;
  if (!v) return;
  BOOL nowActive = active != 0;
  BOOL wasActive = v.imeActive;
  // Try once per activation or new field. A host can intentionally resign
  // its responder while the same field continues drawing.
  BOOL recoverFocus = nowActive && (!wasActive || v.imeFocusRecoveryPending);
  v.imeFocusRecoveryPending = NO;
  NSRect newCaret = NSMakeRect(x, y, w, h);
  NSRange newSel = NSMakeRange(a, b - a);
  NSString *newMirror = mb_ns_from_string(text) ?: @"";
  NSString *oldMirror = v.mirror ?: @"";
  BOOL changed = (wasActive != nowActive) || !NSEqualRects(v.caretRect, newCaret) ||
                 !NSEqualRanges(v.sel, newSel) || ![oldMirror isEqualToString:newMirror];
  v.imeActive = nowActive;
  v.caretRect = newCaret;
  v.mirror = newMirror;
  v.sel = newSel;
  NSWindow *window = v.window;
  // External native controls keep focus until they release it; an Invar-owned web page in the same window yields to a
  // focused field activation.
  NSResponder *fr = window.firstResponder;
  NSView *page = nil;
  if (recoverFocus && window.isKeyWindow && mac_slot_may_focus(win_slot_of(win_active)) &&
      (!fr || fr == window ||
       ((page = mac_page_with_keys(window)) && mac_page_wid(window, page) == win_active))) {
    [window makeFirstResponder:v];
  }
  if (!nowActive && (wasActive || [v hasMarkedText])) mb_host_ime_let_go();
  if ((changed || recoverFocus) && mac_ime_owns_context(v)) {
    [v.inputContext invalidateCharacterCoordinates];
  }
}
