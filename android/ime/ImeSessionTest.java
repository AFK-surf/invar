package dev.invar;

/** Pure-JDK unit tests for Android main-thread IME causal edit epoch state machine. */
public final class ImeSessionTest {
    private static int failures;

    private static void expectEq(String name, Object actual, Object expected) {
        if (actual == null ? expected != null : !actual.equals(expected)) {
            System.err.println("FAIL " + name + ": got " + actual + ", expected " + expected);
            failures++;
        }
    }

    private static void expectBool(String name, boolean actual, boolean expected) {
        if (actual != expected) {
            System.err.println("FAIL " + name + ": got " + actual + ", expected " + expected);
            failures++;
        }
    }

    private static void expectInt(String name, int actual, int expected) {
        if (actual != expected) {
            System.err.println("FAIL " + name + ": got " + actual + ", expected " + expected);
            failures++;
        }
    }

    public static void main(String[] args) {
        // 1. Unfocused -> focus editor -> SHOW_KEYBOARD, positive epoch, atomic text/selection sync.
        {
            ImeSession s = new ImeSession();
            ImeSession.Decision d = s.apply(
                    new ImeSession.Snapshot(true, false, 0, 1, false, "hello", 2, 5, 0),
                    0, false, false, false, false, false, false
            );
            expectEq("focus editor action", d.action, ImeSession.Action.SHOW_KEYBOARD);
            expectBool("focus editor invalidates conn", d.invalidateConnection, true);
            expectBool("focus editor syncEditableInPlace", d.syncEditableInPlace, false);
            expectBool("mainActive true", s.mainActive, true);
            expectBool("mainCatching false", s.mainCatching, false);
            expectInt("mainSession +1", s.mainSession, 1);
            expectEq("mainText hello", s.mainText, "hello");
            expectInt("mainSelStart 2", s.mainSelStart, 2);
            expectInt("mainSelEnd 5", s.mainSelEnd, 5);
        }

        // 2. Identical-text editor switch (A "abc" -> B "abc", epoch +2) with in-flight edit from old epoch.
        {
            ImeSession s = new ImeSession();
            s.apply(new ImeSession.Snapshot(true, false, 0, 1, false, "abc", 3, 3, 0),
                    0, false, false, false, false, false, true);
            ImeSession.Decision dSwitch = s.apply(
                    new ImeSession.Snapshot(true, false, 0, 2, false, "abc", 3, 3, 2),
                    5, true, false, false, false, false, true
            );
            expectEq("same-text switch restarts input", dSwitch.action, ImeSession.Action.RESTART_INPUT);
            expectBool("same-text switch invalidates conn", dSwitch.invalidateConnection, true);
            expectInt("same-text switch updates session", s.mainSession, 2);
            expectInt("same-text switch resets epochSentBase", s.epochSentBase, 5);
            expectBool("old epoch dead task does not block new epoch", s.isInFlightInEpoch(5, 2), false);

            ImeSession.Decision dSel = s.apply(
                    new ImeSession.Snapshot(true, false, 0, 2, false, "abc", 1, 2, 2),
                    5, true, true, false, false, false, true
            );
            expectEq("new epoch selection update succeeds", dSel.action, ImeSession.Action.UPDATE_SELECTION);
            expectBool("new epoch selection syncEditableInPlace", dSel.syncEditableInPlace, true);
            expectInt("new epoch mainSelStart", s.mainSelStart, 1);
            expectInt("new epoch mainSelEnd", s.mainSelEnd, 2);
        }

        // 3. App-side Field::set / Field::take / Field::pick bumps epoch even while IME edit is in-flight.
        {
            ImeSession s = new ImeSession();
            s.apply(new ImeSession.Snapshot(true, false, 0, 1, false, "draft", 5, 5, 0),
                    0, false, false, false, false, false, true);
            ImeSession.Decision d = s.apply(
                    new ImeSession.Snapshot(true, false, 0, 2, false, "", 0, 0, 1),
                    3, true, true, true, false, false, true
            );
            expectEq("app edit epoch bump restarts input", d.action, ImeSession.Action.RESTART_INPUT);
            expectBool("app edit epoch bump invalidates conn", d.invalidateConnection, true);
            expectInt("app edit epoch bump session", s.mainSession, 2);
            expectEq("app edit epoch bump clears text", s.mainText, "");
            expectInt("app edit epoch bump resets epochSentBase", s.epochSentBase, 3);
        }

        // 4. Same-epoch normal ime_action change (0 -> 1):
        //    4a/4b preserve local text when pending in-flight/composing/batch exists;
        //    4c adopts authoritative app text when no pending local state exists (e.g. hardware Backspace).
        {
            // 4a. In-flight edit (taken < imeSent), preserveLocalOnActionChange = true
            ImeSession s = new ImeSession();
            s.apply(new ImeSession.Snapshot(true, false, 0, 1, false, "hi", 2, 2, 0),
                    0, false, false, false, false, false, true);
            ImeSession.Snapshot actionSnap = new ImeSession.Snapshot(true, false, 1, 1, false, "hi", 2, 2, 0);
            expectBool("detects same-epoch action restart (in-flight)",
                    s.willRestartSameEpochEditorForActionChange(actionSnap), true);
            s.recordLocalEdit(1, "hix", 3, 3);
            ImeSession.Decision d = s.apply(actionSnap, 2, true, true, false, true, false, true);
            expectEq("normal action change restarts input (in-flight)", d.action, ImeSession.Action.RESTART_INPUT);
            expectBool("normal action change invalidates conn", d.invalidateConnection, true);
            expectInt("normal action change updates mainImeAction", s.mainImeAction, 1);
            expectEq("normal action change keeps live in-flight text", s.mainText, "hix");
            expectInt("normal action change keeps live selStart", s.mainSelStart, 3);

            // 4b. Confirmed composing state (taken == imeSent, app snap text "hi" excludes marked "ni"),
            //     preserveLocalOnActionChange = true
            ImeSession s2 = new ImeSession();
            s2.apply(new ImeSession.Snapshot(true, false, 0, 1, false, "hi", 2, 2, 0),
                    0, false, false, false, false, false, true);
            ImeSession.Snapshot actionSnap2 = new ImeSession.Snapshot(true, false, 1, 1, false, "hi", 2, 2, 2);
            expectBool("detects same-epoch action restart (confirmed composing)",
                    s2.willRestartSameEpochEditorForActionChange(actionSnap2), true);
            s2.recordLocalEdit(1, "hini", 4, 4);
            ImeSession.Decision d2 = s2.apply(actionSnap2, 2, true, true, false, true, false, true);
            expectEq("normal action change restarts input (confirmed)", d2.action, ImeSession.Action.RESTART_INPUT);
            expectEq("confirmed composing text preserved across action change", s2.mainText, "hini");
            expectInt("confirmed composing selStart preserved", s2.mainSelStart, 4);

            // 4c. No in-flight, no composing, no open batch (preserveLocalOnActionChange = false):
            //     hardware Backspace deleted "abc" -> "ab" on same frame as action 0 -> 1.
            ImeSession s3 = new ImeSession();
            s3.apply(new ImeSession.Snapshot(true, false, 0, 1, false, "abc", 3, 3, 0),
                    0, false, false, false, false, false, true);
            ImeSession.Snapshot actionSnap3 = new ImeSession.Snapshot(true, false, 1, 1, false, "ab", 2, 2, 0);
            ImeSession.Decision d3 = s3.apply(actionSnap3, 0, true, true, false, false, false, true);
            expectEq("clean action change restarts input", d3.action, ImeSession.Action.RESTART_INPUT);
            expectEq("clean action change adopts authoritative app text", s3.mainText, "ab");
            expectInt("clean action change adopts authoritative selStart", s3.mainSelStart, 2);
            expectInt("clean action change adopts authoritative selEnd", s3.mainSelEnd, 2);
        }

        // 4d. Focus moved between a plain field, a number's and a number with a fraction's (ime_action 0 -> 3 -> 7 -> 0,
        //     the same session): each change makes the keyboard again (restartInput), so the input method is asked
        //     for the new EditorInfo (ImeKinds), its words as the app says them.
        {
            ImeSession s = new ImeSession();
            s.apply(new ImeSession.Snapshot(true, false, 0, 1, false, "ab", 2, 2, 0),
                    0, false, false, false, false, false, true);
            int[] kinds = {3, 7, 0, 7};
            String[] texts = {"12", "1.5", "note", "2,25"};
            for (int i = 0; i < kinds.length; i++) {
                ImeSession.Snapshot next = new ImeSession.Snapshot(true, false, kinds[i], 1, false, texts[i],
                        texts[i].length(), texts[i].length(), 0);
                expectBool("kind change to " + kinds[i] + " detected", s.willRestartSameEpochEditorForActionChange(next), true);
                ImeSession.Decision d = s.apply(next, 0, true, true, false, false, false, true);
                expectEq("kind change to " + kinds[i] + " restarts input", d.action, ImeSession.Action.RESTART_INPUT);
                expectInt("kind change to " + kinds[i] + " taken", s.mainImeAction, kinds[i]);
                expectEq("kind change to " + kinds[i] + " takes the field's words", s.mainText, texts[i]);
            }
            // (the same kind said again, each frame: nothing made again)
            ImeSession.Snapshot same = new ImeSession.Snapshot(true, false, 7, 1, false, "2,25", 4, 4, 0);
            expectBool("same kind again no restart", s.willRestartSameEpochEditorForActionChange(same), false);
        }

        // 4e. A document's whose paste takes HTML (ime_action 8) has a plain field's keyboard: nothing started again
        //     between the two, the kind taken all the same; another kind's change still starts it again.
        {
            ImeSession s = new ImeSession();
            s.apply(new ImeSession.Snapshot(true, false, 0, 1, false, "ab", 2, 2, 0),
                    0, false, false, false, false, false, true);
            int[] kinds = {8, 0, 8};
            for (int kind : kinds) {
                ImeSession.Snapshot next = new ImeSession.Snapshot(true, false, kind, 1, false, "ab", 2, 2, 0);
                expectBool("plain keyboard kept, kind " + kind, s.willRestartSameEpochEditorForActionChange(next), false);
                ImeSession.Decision d = s.apply(next, 0, true, true, false, false, false, true);
                expectBool("input not restarted, kind " + kind, d.action == ImeSession.Action.RESTART_INPUT, false);
                expectInt("kind taken", s.mainImeAction, kind);
            }
            ImeSession.Snapshot search = new ImeSession.Snapshot(true, false, 1, 1, false, "ab", 2, 2, 0);
            expectBool("a search's keyboard from a document's", s.willRestartSameEpochEditorForActionChange(search), true);
        }

        // 4f. A paste reads the clipboard's HTML in a document alone, where there is some, never as plain text.
        for (int kind = 0; kind <= 9; kind++) {
            expectBool("HTML pasted, kind " + kind, ImeSession.pasteReadsHtml(kind, true, false), kind == 8);
            expectBool("no HTML there, kind " + kind, ImeSession.pasteReadsHtml(kind, false, false), false);
            expectBool("as plain text, kind " + kind, ImeSession.pasteReadsHtml(kind, true, true), false);
        }

        // 5. Enter/exit secret mode (ime_action == 4) and unfocus clears mainText immediately.
        {
            ImeSession s = new ImeSession();
            s.apply(new ImeSession.Snapshot(true, false, 0, 1, false, "plain", 5, 5, 0),
                    0, false, false, false, false, false, true);
            ImeSession.Decision dEnter = s.apply(
                    new ImeSession.Snapshot(true, false, 4, 1, false, "s3cr3t", 6, 6, 0),
                    0, true, true, false, false, false, true
            );
            expectEq("enter secret restarts input", dEnter.action, ImeSession.Action.RESTART_INPUT);
            expectBool("enter secret invalidates conn", dEnter.invalidateConnection, true);
            expectInt("enter secret action", s.mainImeAction, 4);

            ImeSession.Decision dExit = s.apply(
                    new ImeSession.Snapshot(true, false, 0, 1, false, "plain2", 6, 6, 0),
                    0, true, true, false, false, false, true
            );
            expectEq("exit secret restarts input", dExit.action, ImeSession.Action.RESTART_INPUT);
            expectBool("exit secret invalidates conn", dExit.invalidateConnection, true);

            ImeSession.Decision dHide = s.apply(
                    new ImeSession.Snapshot(false, false, 0, 0, false, "stale", 0, 0, 0),
                    0, true, false, false, false, false, true
            );
            expectEq("unfocus hides keyboard", dHide.action, ImeSession.Action.HIDE_KEYBOARD);
            expectBool("unfocus invalidates conn", dHide.invalidateConnection, true);
            expectEq("unfocus wipes mainText", s.mainText, "");
            expectInt("unfocus resets mainSession", s.mainSession, 0);
        }

        // 6. Editor <-> KeyCatcher transition (positive <-> negative epoch).
        {
            ImeSession s = new ImeSession();
            s.apply(new ImeSession.Snapshot(true, false, 0, 1, false, "secret-draft", 12, 12, 0),
                    0, false, false, false, false, false, true);
            int gen0 = s.mainCatcherGen;
            ImeSession.Decision dCatch = s.apply(
                    new ImeSession.Snapshot(true, true, 0, -2, false, "should-be-ignored", 5, 5, 0),
                    0, true, false, false, false, false, true
            );
            expectEq("editor -> catcher restarts input", dCatch.action, ImeSession.Action.RESTART_INPUT);
            expectBool("editor -> catcher invalidates conn", dCatch.invalidateConnection, true);
            expectBool("mainCatching true", s.mainCatching, true);
            expectInt("negative catcher epoch", s.mainSession, -2);
            expectEq("catcher wipes mainText", s.mainText, "");
            expectInt("catcher increments mainCatcherGen", s.mainCatcherGen, gen0 + 1);

            ImeSession.Decision dBack = s.apply(
                    new ImeSession.Snapshot(true, false, 0, 3, false, "back", 4, 4, 0),
                    0, false, false, false, false, false, true
            );
            expectEq("catcher -> editor restarts input", dBack.action, ImeSession.Action.RESTART_INPUT);
            expectBool("catcher -> editor invalidates conn", dBack.invalidateConnection, true);
            expectBool("mainCatching false", s.mainCatching, false);
            expectInt("positive editor epoch", s.mainSession, 3);
            expectEq("editor restores text", s.mainText, "back");
        }

        // 7. Same-epoch in-place selection update, text clear -> RESTART_INPUT, and in-flight suppression -> NONE.
        {
            ImeSession s = new ImeSession();
            s.apply(new ImeSession.Snapshot(true, false, 0, 1, false, "hello", 5, 5, 0),
                    0, false, false, false, false, false, true);
            ImeSession.Decision dSel = s.apply(
                    new ImeSession.Snapshot(true, false, 0, 1, false, "hello", 1, 3, 0),
                    0, true, true, false, false, false, true
            );
            expectEq("same-epoch selection update", dSel.action, ImeSession.Action.UPDATE_SELECTION);
            expectBool("same-epoch selection syncEditableInPlace", dSel.syncEditableInPlace, true);

            ImeSession.Decision dClr = s.apply(
                    new ImeSession.Snapshot(true, false, 0, 1, false, "", 0, 0, 0),
                    0, true, true, true, false, false, true
            );
            expectEq("same-epoch clear restarts input", dClr.action, ImeSession.Action.RESTART_INPUT);
            expectBool("same-epoch clear invalidates conn", dClr.invalidateConnection, true);

            s.apply(new ImeSession.Snapshot(true, false, 0, 1, false, "typing", 6, 6, 4),
                    4, true, true, false, false, false, true);
            ImeSession.Decision dInFlight = s.apply(
                    new ImeSession.Snapshot(true, false, 0, 1, false, "stale", 5, 5, 2),
                    5, true, true, false, false, false, true
            );
            expectEq("same-epoch in-flight suppressed", dInFlight.action, ImeSession.Action.NONE);
            expectBool("same-epoch in-flight no invalidate", dInFlight.invalidateConnection, false);
            expectEq("same-epoch in-flight preserves mainText", s.mainText, "typing");
        }

        // 8. letGo == true forces RESTART_INPUT + invalidation even on same epoch and identical text.
        {
            ImeSession s = new ImeSession();
            s.apply(new ImeSession.Snapshot(true, false, 0, 1, false, "abc", 3, 3, 0),
                    0, false, false, false, false, false, true);
            ImeSession.Decision d = s.apply(
                    new ImeSession.Snapshot(true, false, 0, 1, true, "abc", 3, 3, 0),
                    0, true, false, false, false, false, true
            );
            expectEq("letGo forces RESTART_INPUT", d.action, ImeSession.Action.RESTART_INPUT);
            expectBool("letGo invalidates conn", d.invalidateConnection, true);
        }

        // 9. Repeated unfocus is idempotent -> NONE.
        {
            ImeSession s = new ImeSession();
            ImeSession.Decision d1 = s.apply(
                    new ImeSession.Snapshot(false, false, 0, 0, false, "", 0, 0, 0),
                    0, false, false, false, false, false, false
            );
            expectEq("initial unfocus is NONE", d1.action, ImeSession.Action.NONE);
            expectBool("initial unfocus no invalidate", d1.invalidateConnection, false);

            s.apply(new ImeSession.Snapshot(true, false, 0, 1, false, "x", 1, 1, 0),
                    0, false, false, false, false, false, true);
            ImeSession.Decision dHide = s.apply(
                    new ImeSession.Snapshot(false, false, 0, 0, false, "", 0, 0, 0),
                    0, true, false, false, false, false, true
            );
            expectEq("first unfocus hides", dHide.action, ImeSession.Action.HIDE_KEYBOARD);
            ImeSession.Decision dAgain = s.apply(
                    new ImeSession.Snapshot(false, false, 0, 0, false, "", 0, 0, 0),
                    0, false, false, false, false, false, false
            );
            expectEq("second unfocus is NONE", dAgain.action, ImeSession.Action.NONE);
            expectBool("second unfocus no invalidate", dAgain.invalidateConnection, false);
        }

        // 10. Same-epoch recordLocalEdit keeps live text across system-triggered reconnect.
        {
            ImeSession s = new ImeSession();
            s.apply(new ImeSession.Snapshot(true, false, 0, 1, false, "x", 1, 1, 0),
                    0, false, false, false, false, false, true);
            s.recordLocalEdit(1, "xy", 2, 2);
            expectEq("reconnect sees live local text", s.mainText, "xy");
            expectInt("reconnect sees live selStart", s.mainSelStart, 2);
            expectInt("reconnect sees live selEnd", s.mainSelEnd, 2);
            expectEq("appText remains app baseline", s.appText, "x");
            s.recordLocalEdit(99, "wrong", 5, 5);
            expectEq("stale epoch recordLocalEdit ignored", s.mainText, "xy");
        }

        // 11. onViewSwitched fences old viewGen snapshots until app-thread resync snapshot with nextViewGen arrives.
        {
            ImeSession s = new ImeSession();
            s.apply(new ImeSession.Snapshot(true, false, 0, 1, false, "x", 1, 1, 0, 1),
                    0, false, false, false, false, false, true);
            s.recordLocalEdit(1, "xy", 2, 2);  // imeSent = 1 (already applied on app thread before switch)
            s.recordLocalEdit(1, "xyz", 3, 3); // imeSent = 2 (will be dropped by viewGen on app thread)

            s.onViewSwitched(2, 2, false);
            expectBool("awaiting view sync immediately after switch", s.isAwaitingViewSync(), true);

            // Stale viewGen=1 snapshot queued before switch is fenced (does not release view sync).
            ImeSession.Decision dOld = s.apply(
                    new ImeSession.Snapshot(true, false, 0, 1, false, "x", 1, 1, 0, 1),
                    2, false, false, false, false, false, true
            );
            expectEq("stale viewGen=1 snapshot returns NONE", dOld.action, ImeSession.Action.NONE);
            expectBool("still awaiting view sync after stale viewGen=1", s.isAwaitingViewSync(), true);

            // Authoritative resync snapshot with viewGen=2 arrives carrying app-applied "xy".
            ImeSession.Decision dResync = s.apply(
                    new ImeSession.Snapshot(true, false, 0, 1, false, "xy", 2, 2, 1, 2),
                    2, false, false, false, false, false, true
            );
            expectBool("view sync cleared on viewGen=2 resync", s.isAwaitingViewSync(), false);
            expectEq("resync triggers RESTART_INPUT", dResync.action, ImeSession.Action.RESTART_INPUT);
            expectBool("resync invalidates connection", dResync.invalidateConnection, true);
            expectEq("resync adopts authoritative xy", s.mainText, "xy");
            expectEq("resync updates appText xy", s.appText, "xy");
            expectInt("resync updates selStart 2", s.mainSelStart, 2);
            expectInt("resync resets epochSentBase", s.epochSentBase, 2);
            expectBool("dropped old-view edit does not block new view", s.isInFlightInEpoch(2, 1), false);

            // Subsequent app-side selection update on viewGen=2 works cleanly.
            ImeSession.Decision dSel = s.apply(
                    new ImeSession.Snapshot(true, false, 0, 1, false, "xy", 0, 2, 1, 2),
                    2, true, true, false, false, false, true
            );
            expectEq("new view accepts app selection update", dSel.action, ImeSession.Action.UPDATE_SELECTION);
            expectBool("new view syncEditableInPlace", dSel.syncEditableInPlace, true);

            // Switching to viewGen=3 when app is now unfocused hides keyboard on resync.
            s.onViewSwitched(3, 2, false);
            expectBool("awaiting view sync for viewGen=3", s.isAwaitingViewSync(), true);
            ImeSession.Decision dHide = s.apply(
                    new ImeSession.Snapshot(false, false, 0, 0, false, "", 0, 0, 1, 3),
                    2, false, false, false, false, false, true
            );
            expectBool("viewGen=3 unfocused resync clears fence", s.isAwaitingViewSync(), false);
            expectEq("viewGen=3 unfocused resync hides keyboard", dHide.action, ImeSession.Action.HIDE_KEYBOARD);
        }

        // 12. textMenu targetEpoch binding guards both field menus and static text menus.
        {
            // Field A menu (targetEpoch=1)
            expectBool("field A menu allowed on field A", ImeSession.allowsTextMenuAction(2, 2, 1, 1), true);
            expectBool("field A menu blocked after switching to field B", ImeSession.allowsTextMenuAction(2, 2, 2, 1), false);
            expectBool("field A menu blocked after blur", ImeSession.allowsTextMenuAction(2, 2, 0, 1), false);
            expectBool("field A menu blocked on stale viewGen", ImeSession.allowsTextMenuAction(3, 2, 1, 1), false);

            // Static paragraph menu (targetEpoch=0) remains valid even while an editor is focused (appImeEpoch=2)
            expectBool("static menu allowed when unfocused", ImeSession.allowsTextMenuAction(2, 2, 0, 0), true);
            expectBool("static menu still allowed while editor focused", ImeSession.allowsTextMenuAction(2, 2, 2, 0), true);
            expectBool("static menu blocked on stale viewGen", ImeSession.allowsTextMenuAction(3, 2, 0, 0), false);
        }

        // 13. Rapid A(1) -> B(2) -> C(3) view switches fence both viewGen=1 and viewGen=2 until viewGen=3 arrives.
        {
            ImeSession s = new ImeSession();
            s.apply(new ImeSession.Snapshot(true, false, 0, 1, false, "hi", 2, 2, 0, 1),
                    0, false, false, false, false, false, true);
            s.recordLocalEdit(1, "hini", 4, 4);
            // Rapid switch A(1) -> B(2) -> C(3) before app thread catches up.
            s.onViewSwitched(2, 1, false);
            s.onViewSwitched(3, 1, false);
            expectBool("awaiting view sync for C(3)", s.isAwaitingViewSync(), true);

            // Stale viewGen=1 snapshot from A is fenced.
            ImeSession.Decision d1 = s.apply(
                    new ImeSession.Snapshot(true, false, 0, 1, false, "hi", 2, 2, 0, 1),
                    1, false, false, false, false, false, true
            );
            expectEq("stale viewGen=1 fenced", d1.action, ImeSession.Action.NONE);
            expectBool("still awaiting C(3) after viewGen=1", s.isAwaitingViewSync(), true);

            // Intermediate viewGen=2 snapshot from B is also fenced.
            ImeSession.Decision d2 = s.apply(
                    new ImeSession.Snapshot(true, false, 0, 2, false, "hini", 4, 4, 1, 2),
                    1, false, false, false, false, false, true
            );
            expectEq("intermediate viewGen=2 fenced", d2.action, ImeSession.Action.NONE);
            expectBool("still awaiting C(3) after viewGen=2", s.isAwaitingViewSync(), true);

            // Authoritative viewGen=3 resync snapshot from C releases fence with committed "hini".
            ImeSession.Decision d3 = s.apply(
                    new ImeSession.Snapshot(true, false, 0, 2, false, "hini", 4, 4, 1, 3),
                    1, false, false, false, false, false, true
            );
            expectBool("viewGen=3 releases viewSync fence", s.isAwaitingViewSync(), false);
            expectEq("viewGen=3 triggers RESTART_INPUT", d3.action, ImeSession.Action.RESTART_INPUT);
            expectEq("viewGen=3 seeds committed hini", s.mainText, "hini");
            expectInt("viewGen=3 seeds selStart 4", s.mainSelStart, 4);

            // Falsifiable stale viewGen=2 snapshot with acknowledged taken==imeSent (1) and imeAction=1:
            // without the viewGen guard this would trigger action-change RESTART_INPUT and overwrite baselines.
            ImeSession.Snapshot staleB = new ImeSession.Snapshot(
                    true, false, 1, 2, false, "stale-from-B", 0, 0, 1, 2
            );
            expectBool("staleB detected by isStaleViewSnapshot", s.isStaleViewSnapshot(staleB), true);
            expectBool("staleB rejected by willRestartSameEpochEditorForActionChange",
                    s.willRestartSameEpochEditorForActionChange(staleB), false);
            ImeSession.Decision dLate = s.apply(
                    staleB, 1, true, true, false, false, false, true
            );
            expectEq("staleB apply returns NONE", dLate.action, ImeSession.Action.NONE);
            expectEq("staleB does not overwrite mainText", s.mainText, "hini");
            expectEq("staleB does not overwrite appText", s.appText, "hini");

            // First edit on C produces "hiniw" cleanly.
            s.recordLocalEdit(2, "hiniw", 5, 5);
            expectEq("first edit on C produces hiniw", s.mainText, "hiniw");
        }

        // 14. A view made anew where the keyboard was up (a fold's activity made again): the field's again, the keyboard
        // asked for with it, once; not where it was away, nor once nothing has the focus.
        {
            ImeSession s = new ImeSession();
            s.apply(new ImeSession.Snapshot(true, false, 0, 1, false, "hi", 2, 2, 0, 1),
                    0, false, false, false, false, false, false);
            s.onViewSwitched(2, 0, true);
            // (made again before the app answered: the new view's own keyboard is not up yet)
            s.onViewSwitched(3, 0, false);
            expectBool("nothing started while the app has not answered", s.needsReconnect(false, true), false);
            ImeSession.Decision d = s.apply(new ImeSession.Snapshot(true, false, 0, 1, false, "hi", 2, 2, 0, 3),
                    0, false, false, false, false, false, false);
            expectEq("the new view's input started", d.action, ImeSession.Action.RESTART_INPUT);
            expectBool("the keyboard asked for again", d.retryShowOnTap, true);
            s.onViewSwitched(4, 0, false);
            d = s.apply(new ImeSession.Snapshot(true, false, 0, 1, false, "hi", 2, 2, 0, 4),
                    0, false, false, false, false, false, false);
            expectBool("not asked for where it was away", d.retryShowOnTap, false);
            s.onViewSwitched(5, 0, false);
            d = s.apply(new ImeSession.Snapshot(true, false, 0, 1, false, "hi", 2, 2, 0, 5),
                    0, false, false, false, false, true, false);
            expectBool("a tap on the new view before the app answered is not lost", d.retryShowOnTap, true);
            s.apply(new ImeSession.Snapshot(false, false, 0, 0, false, "", 0, 0, 0, 5),
                    0, false, false, false, false, false, false);
            s.onViewSwitched(6, 0, true);
            d = s.apply(new ImeSession.Snapshot(true, false, 0, 2, false, "", 0, 0, 0, 6),
                    0, false, false, false, false, false, false);
            expectEq("focused as the view came: shown as any", d.action, ImeSession.Action.SHOW_KEYBOARD);
            expectBool("nothing owed from no field", d.retryShowOnTap, false);
        }

        // 15. The field focused and its connection gone: started again, its words kept, whether or not a keyboard shows.
        {
            ImeSession s = new ImeSession();
            expectBool("no field: nothing to start", s.needsReconnect(false, true), false);
            s.apply(new ImeSession.Snapshot(true, false, 0, 1, false, "a", 1, 1, 0),
                    0, false, false, false, false, false, true);
            s.recordLocalEdit(1, "ab", 2, 2);
            ImeSession.Decision d = s.apply(new ImeSession.Snapshot(true, false, 0, 1, false, "a", 1, 1, 0),
                    1, false, false, false, false, true, true);
            expectEq("the tap itself starts nothing", d.action, ImeSession.Action.NONE);
            expectBool("keyboard up, no connection: started again", s.needsReconnect(false, false), true);
            expectEq("what was typed is what it is started with", s.mainText, "ab");
            expectBool("keyboard up, connected: left as it is", s.needsReconnect(true, false), false);
            expectBool("tapped with the keyboard away: started again", s.needsReconnect(true, true), true);
            s.apply(new ImeSession.Snapshot(false, false, 0, 0, false, "", 0, 0, 1),
                    1, false, false, false, false, false, true);
            expectBool("let go of: nothing to start", s.needsReconnect(false, true), false);
        }

        // 16. Boundary Backspace / Forward Delete / deleteSurroundingText forwarding, matchesAppState, and InputQueue ordering.
        {
            // Collapsed caret at block start/end -> forwards key 1/2 even when a spell-check composing region covers the word.
            expectInt("backspace at start forwards key 1", ImeSession.boundaryDeleteKeyCode(true, 0, 0, 5), 1);
            expectInt("backspace at start of empty text forwards key 1", ImeSession.boundaryDeleteKeyCode(true, 0, 0, 0), 1);
            expectInt("forward delete at end of empty text forwards key 2", ImeSession.boundaryDeleteKeyCode(false, 0, 0, 0), 2);
            expectInt("forward delete at end forwards key 2", ImeSession.boundaryDeleteKeyCode(false, 5, 5, 5), 2);
            // Mid-text or non-collapsed selection -> handled locally (0).
            expectInt("backspace mid-text stays local", ImeSession.boundaryDeleteKeyCode(true, 2, 2, 5), 0);
            expectInt("forward delete mid-text stays local", ImeSession.boundaryDeleteKeyCode(false, 2, 2, 5), 0);
            expectInt("backspace with selection stays local", ImeSession.boundaryDeleteKeyCode(true, 0, 3, 5), 0);
            expectInt("forward delete with selection stays local", ImeSession.boundaryDeleteKeyCode(false, 2, 5, 5), 0);
            expectInt("uninitialized selection stays local", ImeSession.boundaryDeleteKeyCode(true, -1, -1, 0), 0);

            // deleteSurroundingText* boundary counts (independent of spell-check composing region on the other side).
            expectInt("surrounding before at start forwards count", ImeSession.boundaryDeleteBefore(0, 0, 1), 1);
            expectInt("surrounding before mid-text stays local", ImeSession.boundaryDeleteBefore(1, 1, 2), 0);
            expectInt("surrounding before with selection stays local", ImeSession.boundaryDeleteBefore(0, 2, 1), 0);
            expectInt("surrounding before non-positive ignored", ImeSession.boundaryDeleteBefore(0, 0, 0), 0);

            expectInt("surrounding after at end forwards count", ImeSession.boundaryDeleteAfter(5, 5, 5, 1), 1);
            expectInt("surrounding after at empty end forwards count", ImeSession.boundaryDeleteAfter(0, 0, 0, 2), 2);
            expectInt("surrounding after mid-text stays local", ImeSession.boundaryDeleteAfter(4, 4, 5, 2), 0);
            expectInt("surrounding after with selection stays local", ImeSession.boundaryDeleteAfter(3, 5, 5, 1), 0);
            expectInt("surrounding after non-positive ignored", ImeSession.boundaryDeleteAfter(5, 5, 5, 0), 0);

            // matchesAppState accepts BOTH out-of-band marked (stripped) AND in-place setComposingRegion (full text).
            expectBool("matchesAppState accepts out-of-band Pinyin stripped state",
                    ImeSession.matchesAppState("hello ni", 8, 8, 6, 8, "hello ", 6, 6), true);
            expectBool("matchesAppState accepts in-place setComposingRegion state",
                    ImeSession.matchesAppState("hello world", 8, 8, 6, 11, "hello world", 8, 8), true);
            expectBool("matchesAppState rejects diverged text",
                    ImeSession.matchesAppState("hello world", 8, 8, 6, 11, "hello earth", 8, 8), false);

            // InputQueue guarantees batch-end state snapshot is emitted STRICTLY BEFORE queued Enter / boundary deletes.
            final java.util.ArrayList<String> events = new java.util.ArrayList<>();
            ImeSession.InputQueue q = new ImeSession.InputQueue();
            ImeSession.InputQueue.Sink sink = new ImeSession.InputQueue.Sink() {
                @Override
                public void sendState(String text, int a, int b, int cs, int ce) {
                    events.add("state:" + text + ":" + a + "," + b + ":" + cs + "," + ce);
                }
                @Override
                public void sendKey(int keyCode, int mods) {
                    events.add("key:" + keyCode + ":" + mods);
                }
                @Override
                public void sendDeleteAround(int before, int after) {
                    events.add("del:" + before + "," + after);
                }
            };

            // Case A: batch { finishComposingText(); commitText("\n"); } -> state("hello") MUST precede key(7,0).
            q.beginBatch();
            q.flush(true, "hello", 5, 5, -1, -1, sink); // deferred while batch > 0
            q.emitOrQueueKey(7, 0, sink);               // deferred while batch > 0
            expectInt("nothing sent before endBatch", events.size(), 0);
            expectBool("endBatch returns false at depth 0", q.endBatch(), false);
            q.flush(true, "hello", 5, 5, -1, -1, sink);
            expectInt("2 ordered events emitted at endBatch", events.size(), 2);
            expectEq("state precedes Enter key", events.get(0), "state:hello:5,5:-1,-1");
            expectEq("Enter key emitted after state", events.get(1), "key:7:0");

            // Case B: batch { finishComposingText(); deleteSurroundingText(1, 0) at offset 0; } -> state THEN del(1,0) (never dropped).
            events.clear();
            q.beginBatch();
            q.emitOrQueueDeleteAround(1, 0, sink);
            q.endBatch();
            q.flush(true, "world", 0, 0, -1, -1, sink);
            expectInt("state + boundary delete both delivered", events.size(), 2);
            expectEq("state delivered first", events.get(0), "state:world:0,0:-1,-1");
            expectEq("boundary delete delivered after state", events.get(1), "del:1,0");

            // Case C: batch with unchanged text + boundary delete still flushes del(1,0).
            events.clear();
            q.beginBatch();
            q.emitOrQueueDeleteAround(1, 0, sink);
            q.endBatch();
            q.flush(false, "world", 0, 0, -1, -1, sink);
            expectInt("unchanged-state batch still delivers boundary delete", events.size(), 1);
            expectEq("boundary delete delivered", events.get(0), "del:1,0");

            // Case D: reset drops all queued actions on invalidate.
            events.clear();
            q.beginBatch();
            q.emitOrQueueKey(1, 0, sink);
            q.reset();
            q.flush(false, "", 0, 0, -1, -1, sink);
            expectInt("reset clears pending queued events", events.size(), 0);

            // Case E: clearBatchDepth (flushForReconnect) flushes state THEN preserves queued keys.
            events.clear();
            q.beginBatch();
            q.emitOrQueueKey(7, 0, sink);
            q.clearBatchDepth();
            expectInt("clearBatchDepth resets batchDepth to 0", q.batchDepth(), 0);
            q.flush(true, "hello", 5, 5, -1, -1, sink);
            expectInt("reconnect flush delivers state and queued key", events.size(), 2);
            expectEq("reconnect flush sends state first", events.get(0), "state:hello:5,5:-1,-1");
            expectEq("reconnect flush preserves queued key", events.get(1), "key:7:0");

            // Case F: clearPendingDeletes (acceptAppEdit) drops stale boundary deletes while preserving queued keys.
            events.clear();
            q.beginBatch();
            q.emitOrQueueDeleteAround(1, 0, sink);
            q.emitOrQueueKey(7, 0, sink);
            q.emitOrQueueDeleteAround(0, 2, sink);
            q.emitOrQueueKey(1, 0, sink);
            q.clearPendingDeletes();
            q.endBatch();
            q.flush(false, "app", 3, 3, -1, -1, sink);
            expectInt("clearPendingDeletes keeps only the 2 queued keys", events.size(), 2);
            expectEq("first preserved key is Enter", events.get(0), "key:7:0");
            expectEq("second preserved key is Backspace", events.get(1), "key:1:0");
        }

        // 17. EditTracker single edit, contiguous batch composition, disjoint multi-hunk preservation, and InputQueue op forwarding.
        {
            ImeSession.EditTracker tr = new ImeSession.EditTracker();
            expectBool("fresh tracker hasEdits false", tr.hasEdits(), false);

            // Single insert at offset 5
            tr.record(5, 0, "abc");
            expectBool("single insert hasEdits", tr.hasEdits(), true);
            expectInt("single insert count", tr.size(), 1);
            ImeSession.EditOp[] snap1 = tr.snapshot();
            expectInt("single insert start", snap1[0].start, 5);
            expectInt("single insert end", snap1[0].end, 5);
            expectEq("single insert replacement", snap1[0].replacement, "abc");

            // Contiguous append in same batch coalesces into 1 op
            tr.record(8, 0, "!");
            expectInt("contiguous append stays 1 op", tr.size(), 1);
            ImeSession.EditOp[] snap2 = tr.snapshot();
            expectInt("contiguous append start", snap2[0].start, 5);
            expectInt("contiguous append end", snap2[0].end, 5);
            expectEq("contiguous append replacement", snap2[0].replacement, "abc!");

            // Overlapping delete crossing before start: "01234abc!56" -> delete [4, 7) ("4ab") -> "0123c!56"
            tr.record(4, 3, "");
            expectInt("overlapping delete before start stays 1 op", tr.size(), 1);
            ImeSession.EditOp[] snap3 = tr.snapshot();
            expectInt("overlapping delete start", snap3[0].start, 4);
            expectInt("overlapping delete end", snap3[0].end, 5);
            expectEq("overlapping delete replacement", snap3[0].replacement, "c!");

            // Disjoint edit in same batch (e.g. deleteSurroundingText(1, 1) around a selection) preserves both ops in order.
            tr.reset();
            tr.record(0, 1, ""); // delete 'L' from "L@AliceR" -> "@AliceR"
            tr.record(6, 1, ""); // delete 'R' from "@AliceR" -> "@Alice"
            expectBool("disjoint multi-hunk remains valid", tr.hasEdits(), true);
            expectInt("disjoint multi-hunk count is 2", tr.size(), 2);
            ImeSession.EditOp[] snapMulti = tr.snapshot();
            expectInt("op 0 start", snapMulti[0].start, 0);
            expectInt("op 0 end", snapMulti[0].end, 1);
            expectEq("op 0 replacement", snapMulti[0].replacement, "");
            expectInt("op 1 start", snapMulti[1].start, 6);
            expectInt("op 1 end", snapMulti[1].end, 7);
            expectEq("op 1 replacement", snapMulti[1].replacement, "");

            // Reset restores clean state.
            tr.reset();
            expectBool("reset clears hasEdits", tr.hasEdits(), false);

            // InputQueue.flush forwards multi-op array via sendStateWithOps.
            final java.util.ArrayList<String> opLog = new java.util.ArrayList<>();
            ImeSession.InputQueue q2 = new ImeSession.InputQueue();
            ImeSession.InputQueue.Sink opSink = new ImeSession.InputQueue.Sink() {
                @Override
                public void sendState(String text, int a, int b, int cs, int ce) {
                    opLog.add("plain");
                }
                @Override
                public void sendStateWithOps(String text, int a, int b, int cs, int ce, ImeSession.EditOp[] ops) {
                    StringBuilder sb = new StringBuilder("ops:");
                    if (ops != null) {
                        for (int i = 0; i < ops.length; i++) {
                            if (i > 0) sb.append(",");
                            sb.append(ops[i].start).append("-").append(ops[i].end).append(":").append(ops[i].replacement);
                        }
                    }
                    sb.append("->").append(text);
                    opLog.add(sb.toString());
                }
                @Override
                public void sendKey(int keyCode, int mods) {}
                @Override
                public void sendDeleteAround(int before, int after) {}
            };
            q2.flush(true, "@Alice", 0, 6, -1, -1, snapMulti, opSink);
            expectInt("flush with ops delivered 1 event", opLog.size(), 1);
            expectEq("flush with ops payload matches", opLog.get(0), "ops:0-1:,6-7:->@Alice");
        }

        if (failures != 0) throw new AssertionError(failures + " ImeSession test(s) failed");
        System.out.println("IME session tests passed");
    }
}
