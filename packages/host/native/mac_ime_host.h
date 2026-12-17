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
  // Try once per activation or new field. A host can intentionally resign
  // its responder while the same field continues drawing.
  BOOL recoverFocus = active && (!v.imeActive || v.imeFocusRecoveryPending);
  v.imeFocusRecoveryPending = NO;
  v.imeActive = active != 0;
  v.caretRect = NSMakeRect(x, y, w, h);
  v.mirror = mb_ns_from_string(text);
  v.sel = NSMakeRange(a, b - a);
  NSWindow *window = v.window;
  // Native controls and embedded pages keep focus until they release it.
  if (recoverFocus && window.isKeyWindow &&
      (!window.firstResponder || window.firstResponder == window) && mac_slot_may_focus(win_slot_of(win_active))) {
    [window makeFirstResponder:v];
  }
  if (!active) mb_host_ime_let_go();
  if (mac_ime_owns_context(v)) [v.inputContext invalidateCharacterCoordinates];
}
