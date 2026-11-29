package dev.invar;

import java.util.ArrayDeque;
import java.util.Queue;

/** Pure-JVM unit tests for {@link ImeSession}. Runs without Android SDK. */
public final class ImeSessionTest {
    private static int failures;

    private static void expectEq(String name, Object actual, Object expected) {
        if ((actual == null && expected != null) || (actual != null && !actual.equals(expected))) {
            System.err.println("FAIL " + name + ": got " + actual + ", expected " + expected);
            failures++;
        }
    }

    private static void expect(String name, boolean cond) {
        if (!cond) {
            System.err.println("FAIL " + name);
            failures++;
        }
    }

    /** Scenario 1: imeLetGo + in-flight edit race (taken != imeSent). */
    private static void testLetGoWithInFlightEditRace() {
        ImeSession s = new ImeSession();
        s.onAppFieldSession(1);
        ImeSession.PostDecision d1 = s.onAppSetIme(true, false, 0, false);
        expectEq("s1 initial session", d1.session, 1);
        expect("s1 initial forceRestart", d1.forceRestart);
        s.applyMainSnapshot(true, false, 0, d1.session, d1.catcherGen, "abc", 3, 3);
        int oldConnSession = s.mainSession();
        expect("s1 old conn active before letGo", s.isConnectionActive(oldConnSession));
        expect("s1 app accepts old conn edit before letGo", s.acceptAppEdit(oldConnSession));

        // App cancels composition via imeLetGo while an old edit is still in-flight
        s.onAppLetGo();
        expect("s1 app fence immediately rejects old in-flight edit after letGo", !s.acceptAppEdit(oldConnSession));
        ImeSession.PostDecision d2 = s.onAppSetIme(true, false, 0, false);
        expectEq("s1 post-letGo session advances", d2.session, 2);
        expect("s1 post-letGo sessionChanged", d2.sessionChanged);
        expect("s1 post-letGo forceRestart bypasses taken!=imeSent gate", d2.forceRestart);

        // Main thread applies snapshot -> old connection is invalidated and buffer is NOT preserved
        s.applyMainSnapshot(true, false, 0, d2.session, d2.catcherGen, "authoritative", 5, 5);
        expect("s1 main rejects old conn", !s.isConnectionActive(oldConnSession));
        expect("s1 new conn does not preserve old buffer", !s.shouldPreserveBuffer(oldConnSession));
        expect("s1 new conn is active", s.isConnectionActive(d2.session));
        expectEq("s1 authoritative text", s.mainText(), "authoritative");
        expectEq("s1 authoritative selStart", s.mainSelStart(), 5);
        expectEq("s1 authoritative selEnd", s.mainSelEnd(), 5);
        expect("s1 app accepts new conn edit", s.acceptAppEdit(d2.session));
    }

    /** Scenario 2: imeLetGo with unchanged text (non-clear) still forces restart and does not skip. */
    private static void testLetGoWithUnchangedText() {
        ImeSession s = new ImeSession();
        s.onAppFieldSession(1);
        ImeSession.PostDecision d1 = s.onAppSetIme(true, false, 0, false);
        s.applyMainSnapshot(true, false, 0, d1.session, d1.catcherGen, "same", 4, 4);

        // Same text without letGo -> sessionChanged=false, forceRestart=false, actionChanged=false
        ImeSession.PostDecision steady = s.onAppSetIme(true, false, 0, false);
        expectEq("s2 steady session", steady.session, 1);
        expect("s2 steady sessionChanged false", !steady.sessionChanged);
        expect("s2 steady forceRestart false", !steady.forceRestart);
        expect("s2 steady actionChanged false", !steady.actionChanged);

        // Now imeLetGo with exact same text "same"
        s.onAppLetGo();
        ImeSession.PostDecision d2 = s.onAppSetIme(true, false, 0, false);
        expectEq("s2 letGo same text advances session", d2.session, 2);
        expect("s2 letGo same text sessionChanged true (no early return)", d2.sessionChanged);
        expect("s2 letGo same text forceRestart true", d2.forceRestart);
        s.applyMainSnapshot(true, false, 0, d2.session, d2.catcherGen, "same", 4, 4);
        expect("s2 letGo same text drops previous buffer", !s.shouldPreserveBuffer(d1.session));
    }

    /** Scenario 3: Direct Field A -> Field B switch (no setIme(false), both same and changed imeAction). */
    private static void testDirectFieldSwitch() {
        ImeSession s = new ImeSession();
        s.onAppFieldSession(10);
        ImeSession.PostDecision da = s.onAppSetIme(true, false, 0, false);
        s.applyMainSnapshot(true, false, 0, da.session, da.catcherGen, "fieldA", 6, 6);
        int connA = s.mainSession();

        // Direct switch to Field B: imeFieldSession(11) called BEFORE imeAction and setIme
        s.onAppFieldSession(11);
        expect("s3 app fence immediately rejects in-flight Field A edits", !s.acceptAppEdit(connA));

        ImeSession.PostDecision db = s.onAppSetIme(true, false, 1, false);
        expectEq("s3 Field B gets new session", db.session, 2);
        expect("s3 Field B sessionChanged", db.sessionChanged);
        expect("s3 Field B forceRestart", db.forceRestart);
        expect("s3 Field B actionChanged false (handled by forceRestart)", !db.actionChanged);

        s.applyMainSnapshot(true, false, 1, db.session, db.catcherGen, "fieldB", 0, 0);
        expect("s3 Field A connection invalidated on main", !s.isConnectionActive(connA));
        expect("s3 Field B does NOT inherit Field A buffer", !s.shouldPreserveBuffer(connA));
        expectEq("s3 Field B text", s.mainText(), "fieldB");
        expectEq("s3 Field B mainImeAction", s.mainImeAction(), 1);
        expect("s3 Field B active", s.isConnectionActive(db.session));

        // Direct switch to Field C with identical imeAction (no imeAction call)
        s.onAppFieldSession(12);
        ImeSession.PostDecision dc = s.onAppSetIme(true, false, 1, true);
        expectEq("s3 Field C gets session 3", dc.session, 3);
        expect("s3 Field C forceRestart", dc.forceRestart);
        s.applyMainSnapshot(true, false, 1, dc.session, dc.catcherGen, "", 0, 0);
        expect("s3 Field C does NOT inherit Field B buffer", !s.shouldPreserveBuffer(db.session));
    }

    /** Scenario 4: Same Field A dynamic imeAction change (normal preserves buffer; leaving password or cleared drops buffer & advances session). */
    private static void testSameFieldImeActionChange() {
        ImeSession s = new ImeSession();
        s.onAppFieldSession(1);
        ImeSession.PostDecision d1 = s.onAppSetIme(true, false, 0, false);
        s.applyMainSnapshot(true, false, 0, d1.session, d1.catcherGen, "typing", 6, 6);
        int conn = s.mainSession();

        // Normal same-field action change (0 -> 1, cleared=false): keeps session 1, preserves buffer
        ImeSession.PostDecision dAct = s.onAppSetIme(true, false, 1, false);
        expectEq("s4 same field action change keeps session 1", dAct.session, 1);
        expect("s4 same field action change sets sessionChanged (no early return)", dAct.sessionChanged);
        expect("s4 same field action change forceRestart false", !dAct.forceRestart);
        expect("s4 same field action change actionChanged true", dAct.actionChanged);
        s.applyMainSnapshot(true, false, 1, dAct.session, dAct.catcherGen, "typing", 6, 6);
        expectEq("s4 mainImeAction updated atomically to 1", s.mainImeAction(), 1);
        expect("s4 same session preserves buffer on normal action change", s.shouldPreserveBuffer(conn));
        expect("s4 app still accepts edits for same session", s.acceptAppEdit(conn));

        // Normal same-field action change accompanied by clear (1 -> 2, cleared=true) with in-flight edit race:
        // MUST advance appSession, fence old edits, and forceRestart to drop old buffer!
        ImeSession.PostDecision dActClear = s.onAppSetIme(true, false, 2, true);
        expectEq("s4 actionChanged + cleared advances session to 2", dActClear.session, 2);
        expect("s4 actionChanged + cleared fences old in-flight edits", !s.acceptAppEdit(conn));
        expect("s4 actionChanged + cleared sets forceRestart true", dActClear.forceRestart);
        expect("s4 actionChanged + cleared clears actionChanged (handled by forceRestart)", !dActClear.actionChanged);
        s.applyMainSnapshot(true, false, 2, dActClear.session, dActClear.catcherGen, "", 0, 0);
        expect("s4 actionChanged + cleared drops old buffer", !s.shouldPreserveBuffer(conn));
        expectEq("s4 actionChanged + cleared mainImeAction 2", s.mainImeAction(), 2);
        expectEq("s4 actionChanged + cleared mainText empty", s.mainText(), "");

        // Switch into password (2 -> 4, cleared=false), then leave password (4 -> 0, cleared=false):
        // leaving password MUST advance appSession, fence old password edits, and set forceRestart=true!
        ImeSession.PostDecision dPw = s.onAppSetIme(true, false, 4, false);
        expectEq("s4 entering password keeps session 2", dPw.session, 2);
        expect("s4 entering password actionChanged true", dPw.actionChanged);
        expect("s4 entering password forceRestart false", !dPw.forceRestart);
        s.applyMainSnapshot(true, false, 4, dPw.session, dPw.catcherGen, "secret", 6, 6);
        int pwSession = s.mainSession();

        ImeSession.PostDecision dLeavePw = s.onAppSetIme(true, false, 0, false);
        expectEq("s4 leaving password advances session to 3", dLeavePw.session, 3);
        expect("s4 leaving password immediately fences in-flight password edits", !s.acceptAppEdit(pwSession));
        expect("s4 leaving password sets forceRestart true", dLeavePw.forceRestart);
        expect("s4 leaving password sets actionChanged false (handled by forceRestart)", !dLeavePw.actionChanged);
        expect("s4 leaving password sets sessionChanged true", dLeavePw.sessionChanged);
        s.applyMainSnapshot(true, false, 0, dLeavePw.session, dLeavePw.catcherGen, "", 0, 0);
        expect("s4 leaving password drops old password buffer", !s.shouldPreserveBuffer(pwSession));
        expectEq("s4 leaving password mainImeAction 0", s.mainImeAction(), 0);
        expectEq("s4 leaving password mainText empty", s.mainText(), "");
    }

    /** Scenario 5: Blur (setIme(false)) -> refocus same field: session 1 -> 0 -> 2. */
    private static void testBlurAndRefocus() {
        ImeSession s = new ImeSession();
        s.onAppFieldSession(1);
        ImeSession.PostDecision d1 = s.onAppSetIme(true, false, 0, false);
        s.applyMainSnapshot(true, false, 0, d1.session, d1.catcherGen, "hi", 2, 2);
        expectEq("s5 focus session", d1.session, 1);

        // Blur
        s.onAppFieldSession(0);
        ImeSession.PostDecision dBlur = s.onAppSetIme(false, false, 0, true);
        expectEq("s5 blur session 0", dBlur.session, 0);
        expect("s5 blur sessionChanged", dBlur.sessionChanged);
        expect("s5 blur forceRestart false", !dBlur.forceRestart);
        expect("s5 app rejects old edit after blur", !s.acceptAppEdit(d1.session));
        s.applyMainSnapshot(false, false, 0, dBlur.session, dBlur.catcherGen, "", 0, 0);
        expectEq("s5 mainSession 0 after blur", s.mainSession(), 0);
        expect("s5 main rejects old conn after blur", !s.isConnectionActive(d1.session));

        // Refocus same field
        s.onAppFieldSession(2);
        ImeSession.PostDecision d2 = s.onAppSetIme(true, false, 0, false);
        expectEq("s5 refocus session 2", d2.session, 2);
        expect("s5 refocus forceRestart", d2.forceRestart);
        s.applyMainSnapshot(true, false, 0, d2.session, d2.catcherGen, "hi", 2, 2);
        expect("s5 refocus does not preserve blurred buffer", !s.shouldPreserveBuffer(d1.session));
        expect("s5 refocus conn active", s.isConnectionActive(d2.session));
    }

    /** Scenario 6: KeyCatcher A (-1) -> KeyCatcher B (-2) direct switch & Catcher <-> Editor transitions. */
    private static void testKeyCatcherTransitions() {
        ImeSession s = new ImeSession();
        s.onAppFieldSession(1);
        ImeSession.PostDecision d1 = s.onAppSetIme(true, false, 0, false);
        s.applyMainSnapshot(true, false, 0, d1.session, d1.catcherGen, "editor", 6, 6);
        int connA = s.mainSession();

        // Enter KeyCatcher A: keyCatch(true) -> imeFieldSession(-2) -> setIme(true, catching=true)
        s.onAppKeyCatch(true);
        s.onAppFieldSession(-2);
        ImeSession.PostDecision dCatchA = s.onAppSetIme(true, true, 0, true);
        expectEq("s6 catcher A editor session 0", dCatchA.session, 0);
        expect("s6 catcher A gen > 0", dCatchA.catcherGen > 0);
        expect("s6 catcher A sessionChanged", dCatchA.sessionChanged);
        expect("s6 catcher A forceRestart true", dCatchA.forceRestart);
        expect("s6 app fence rejects old editor edit in catcher", !s.acceptAppEdit(connA));
        expect("s6 app fence accepts catcher A gen", s.acceptAppCatcher(dCatchA.catcherGen));

        s.applyMainSnapshot(true, true, 0, dCatchA.session, dCatchA.catcherGen, "", 0, 0);
        expect("s6 mainCatching true", s.mainCatching());
        expect("s6 main invalidates old MBInput in catcher", !s.isConnectionActive(connA));
        expect("s6 main activates CatchInput A", s.isCatcherActive(dCatchA.catcherGen));

        // Direct KeyCatcher A (-2) -> KeyCatcher B (-3) without keyCatch(false)
        s.onAppFieldSession(-3);
        expect("s6 app fence immediately rejects catcher A gen after switch to B",
                !s.acceptAppCatcher(dCatchA.catcherGen));
        ImeSession.PostDecision dCatchB = s.onAppSetIme(true, true, 0, false);
        expect("s6 catcher B advances catcherGen", dCatchB.catcherGen > dCatchA.catcherGen);
        expect("s6 catcher B sessionChanged true", dCatchB.sessionChanged);
        expect("s6 catcher B forceRestart true", dCatchB.forceRestart);
        expect("s6 app fence accepts catcher B gen", s.acceptAppCatcher(dCatchB.catcherGen));

        s.applyMainSnapshot(true, true, 0, dCatchB.session, dCatchB.catcherGen, "", 0, 0);
        expect("s6 main invalidates CatchInput A", !s.isCatcherActive(dCatchA.catcherGen));
        expect("s6 main activates CatchInput B", s.isCatcherActive(dCatchB.catcherGen));

        // Leave KeyCatcher B -> Field A
        s.onAppKeyCatch(false);
        expect("s6 app fence immediately rejects catcher B gen on exit", !s.acceptAppCatcher(dCatchB.catcherGen));
        s.onAppFieldSession(4);
        ImeSession.PostDecision d2 = s.onAppSetIme(true, false, 0, false);
        expectEq("s6 return from catcher gets editor session 2", d2.session, 2);
        expectEq("s6 return from catcher zeroes catcherGen", d2.catcherGen, 0);
        expect("s6 return from catcher forceRestart true", d2.forceRestart);

        s.applyMainSnapshot(true, false, 0, d2.session, d2.catcherGen, "editor", 6, 6);
        expect("s6 mainCatching false", !s.mainCatching());
        expect("s6 CatchInput B invalidated on main", !s.isCatcherActive(dCatchB.catcherGen));
        expect("s6 return from catcher does not preserve old buffer", !s.shouldPreserveBuffer(connA));
        expect("s6 return from catcher active", s.isConnectionActive(d2.session));
    }

    /** Scenario 7: Burst of password -> plain setIme calls preserves atomic metadata + MAX_VALUE wrap-around + mainActive FIFO. */
    private static void testBurstAndWrapAround() {
        ImeSession s = new ImeSession();
        Queue<Runnable> mainQueue = new ArrayDeque<>();

        // Burst: Field 1 (password action=4, "secret") then Field 2 (plain action=0, "plain") before Main drains
        s.onAppFieldSession(1);
        ImeSession.PostDecision d1 = s.onAppSetIme(true, false, 4, false);
        mainQueue.add(() -> s.applyMainSnapshot(true, false, 4, d1.session, d1.catcherGen, "secret", 6, 6));

        s.onAppFieldSession(2);
        ImeSession.PostDecision d2 = s.onAppSetIme(true, false, 0, false);
        mainQueue.add(() -> s.applyMainSnapshot(true, false, 0, d2.session, d2.catcherGen, "plain", 5, 5));

        expectEq("s7 burst d1 session", d1.session, 1);
        expectEq("s7 burst d2 session", d2.session, 2);
        expectEq("s7 appSession already at 2", s.appSession(), 2);
        expect("s7 transient session 1 edit rejected by app fence", !s.acceptAppEdit(d1.session));
        expect("s7 latest session 2 edit accepted by app fence", s.acceptAppEdit(d2.session));

        // Main drains FIFO #1: password snapshot keeps action=4 atomically with "secret"
        mainQueue.remove().run();
        expectEq("s7 main FIFO #1 session", s.mainSession(), 1);
        expectEq("s7 main FIFO #1 imeAction stays 4 (password)", s.mainImeAction(), 4);
        expectEq("s7 main FIFO #1 text", s.mainText(), "secret");
        expect("s7 main FIFO #1 rejects transient edit on app fence", !s.acceptAppEdit(s.mainSession()));

        // Main drains FIFO #2: plain snapshot atomically switches to action=0 with "plain"
        mainQueue.remove().run();
        expectEq("s7 main FIFO #2 session", s.mainSession(), 2);
        expectEq("s7 main FIFO #2 imeAction is 0 (plain)", s.mainImeAction(), 0);
        expectEq("s7 main FIFO #2 text", s.mainText(), "plain");
        expect("s7 main FIFO #2 drops session 1 buffer", !s.shouldPreserveBuffer(1));
        expect("s7 main FIFO #2 active", s.isConnectionActive(2));

        // Clamp out-of-bounds selection & null text safety
        s.applyMainSnapshot(true, false, 0, 2, 0, null, -5, 99);
        expectEq("s7 null text becomes empty", s.mainText(), "");
        expectEq("s7 selStart clamped to 0", s.mainSelStart(), 0);
        expectEq("s7 selEnd clamped to 0", s.mainSelEnd(), 0);

        // Integer.MAX_VALUE wrap-around for both appSession and appCatcherGen -> must wrap to 1, never 0 or negative
        ImeSession wrap = new ImeSession();
        wrap.setNextSessionForTest(Integer.MAX_VALUE - 1);
        wrap.onAppFieldSession(100);
        expectEq("s7 session reaches MAX_VALUE", wrap.appSession(), Integer.MAX_VALUE);
        wrap.onAppLetGo();
        expectEq("s7 session wraps MAX_VALUE -> 1", wrap.appSession(), 1);
        expect("s7 wrapped session accepted", wrap.acceptAppEdit(1));
        expect("s7 zero session never accepted", !wrap.acceptAppEdit(0));
        expect("s7 negative session never accepted", !wrap.acceptAppEdit(-1));

        wrap.setNextCatcherGenForTest(Integer.MAX_VALUE - 1);
        wrap.onAppFieldSession(-100);
        expectEq("s7 catcherGen reaches MAX_VALUE", wrap.appCatcherGen(), Integer.MAX_VALUE);
        wrap.onAppFieldSession(-101);
        expectEq("s7 catcherGen wraps MAX_VALUE -> 1", wrap.appCatcherGen(), 1);
        expect("s7 wrapped catcherGen accepted", wrap.acceptAppCatcher(1));
        expect("s7 zero catcherGen never accepted", !wrap.acceptAppCatcher(0));
        expect("s7 negative catcherGen never accepted", !wrap.acceptAppCatcher(-1));

        // Fallback when setIme(true) is called without prior imeFieldSession + mainActive FIFO consistency
        ImeSession fallback = new ImeSession();
        expect("s7 mainActive starts false", !fallback.mainActive());
        ImeSession.PostDecision df = fallback.onAppSetIme(true, false, 0, false);
        expectEq("s7 fallback allocates session 1", df.session, 1);
        expect("s7 fallback forceRestart", df.forceRestart);
        expect("s7 mainActive stays false before Main snapshot drains", !fallback.mainActive());
        fallback.applyMainSnapshot(true, false, 0, df.session, df.catcherGen, "ok", 2, 2);
        expect("s7 mainActive true after Main snapshot drains", fallback.mainActive());
        ImeSession.PostDecision dfOff = fallback.onAppSetIme(false, false, 0, true);
        expect("s7 mainActive stays true before Main blur snapshot drains", fallback.mainActive());
        fallback.applyMainSnapshot(false, false, 0, dfOff.session, dfOff.catcherGen, "", 0, 0);
        expect("s7 mainActive false after Main blur snapshot drains", !fallback.mainActive());
    }

    public static void main(String[] args) {
        testLetGoWithInFlightEditRace();
        testLetGoWithUnchangedText();
        testDirectFieldSwitch();
        testSameFieldImeActionChange();
        testBlurAndRefocus();
        testKeyCatcherTransitions();
        testBurstAndWrapAround();
        if (failures != 0) throw new AssertionError(failures + " IME session test(s) failed");
        System.out.println("IME session tests passed");
    }
}
