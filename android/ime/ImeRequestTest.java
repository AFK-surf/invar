package dev.invar;

/** Runs on a JVM without Android; see scripts/check-android-host.sh. */
public final class ImeRequestTest {
    private static int failures;

    private static void expect(String name, boolean actual, boolean expected) {
        if (actual != expected) {
            System.err.println("FAIL " + name + ": got " + actual + ", expected " + expected);
            failures++;
        }
    }

    /** A window and its input method: a show is taken only for the view it serves. */
    private static final class Window implements ImeRequest.Port {
        boolean focused, served;
        int asked, shown;

        @Override public boolean windowFocused() { return focused; }

        @Override public boolean show() {
            asked++;
            if (served) shown++;
            return served;
        }
    }

    public static void main(String[] args) {
        // A focused window whose view is served: shown at once, whoever controls the keyboard's insets, and once.
        {
            ImeRequest r = new ImeRequest();
            Window w = new Window();
            w.focused = w.served = true;
            expect("nothing owed asks nothing", r.ask(w), false);
            r.want();
            expect("asked for in a focused window, taken", r.ask(w), true);
            expect("taken, no longer owed", r.owed(), false);
            r.ask(w);
            expect("asked once", w.asked == 1, true);
        }
        // Asked for before the window has the focus, then before the view is served: kept until it is taken.
        {
            ImeRequest r = new ImeRequest();
            Window w = new Window();
            r.want();
            expect("no focus: not asked", r.ask(w) || w.asked != 0, false);
            w.focused = true;
            expect("the view not served: refused", r.ask(w), false);
            expect("refused, still owed", r.owed(), true);
            w.served = true;
            expect("served, taken", r.ask(w), true);
            expect("shown once", w.shown == 1, true);
        }
        // Let go of while it waits: not asked for afterwards.
        {
            ImeRequest r = new ImeRequest();
            Window w = new Window();
            r.want();
            r.drop();
            w.focused = w.served = true;
            expect("let go of, not asked", r.ask(w) || w.asked != 0, false);
        }
        expect("a tap with the keyboard away asks again", ImeRequest.retryOnTap(true, false), true);
        expect("a tap with it up does not", ImeRequest.retryOnTap(true, true), false);
        expect("no tap, no asking", ImeRequest.retryOnTap(false, false), false);
        // Started with the keyboard wanted: the connection made inside the start sees it owed, and a show the input
        // method refuses right after (its binding not done) is asked again from what the connection posted.
        {
            ImeRequest r = new ImeRequest();
            Window w = new Window();
            w.focused = true;
            java.util.ArrayList<Runnable> posted = new java.util.ArrayList<>();
            boolean[] owedAtConnect = new boolean[1];
            boolean taken = r.wantAround(() -> {
                // restartInput: onCreateInputConnection there and then (Host.inputConnected), the binding after it
                owedAtConnect[0] = r.owed();
                if (r.owed()) posted.add(() -> r.ask(w));
            }, w);
            expect("owed as the connection is made", owedAtConnect[0], true);
            expect("refused at once, still owed", !taken && r.owed(), true);
            w.served = true;
            for (Runnable p : posted) p.run();
            expect("asked again from the connection's post, taken", !r.owed() && w.shown == 1, true);
        }
        {
            ImeRequest r = new ImeRequest();
            Window w = new Window();
            w.focused = w.served = true;
            java.util.ArrayList<Runnable> posted = new java.util.ArrayList<>();
            expect("taken at once", r.wantAround(() -> { if (r.owed()) posted.add(() -> r.ask(w)); }, w), true);
            for (Runnable p : posted) p.run();
            expect("the post finds nothing owed: shown once", w.shown == 1 && w.asked == 1, true);
        }
        expect("nothing focused: the view takes it", ImeRequest.takesFocus(false, false), true);
        expect("a container focused: the view takes it", ImeRequest.takesFocus(true, false), true);
        expect("a page's field focused: left to it", ImeRequest.takesFocus(true, true), false);
        // Soft-keyboard inset baseline: edge-to-edge measures from the window bottom (no bars subtraction);
        // non-edge subtracts barsBottom and clamps to 0.
        expect("edge ime=0", ImeRequest.imeOverPx(true, 0, 144) == 0, true);
        expect("edge ime<bars reports ime immediately", ImeRequest.imeOverPx(true, 60, 144) == 60, true);
        expect("edge ime>bars keeps full ime height", ImeRequest.imeOverPx(true, 900, 144) == 900, true);
        expect("edge negative ime clamped to 0", ImeRequest.imeOverPx(true, -10, 144) == 0, true);
        expect("non-edge ime=0", ImeRequest.imeOverPx(false, 0, 144) == 0, true);
        expect("non-edge ime<bars clamped to 0", ImeRequest.imeOverPx(false, 60, 144) == 0, true);
        expect("non-edge ime==bars is 0", ImeRequest.imeOverPx(false, 144, 144) == 0, true);
        expect("non-edge ime>bars subtracts bars", ImeRequest.imeOverPx(false, 900, 144) == 756, true);
        // Docked soft keyboard vs hardware-keyboard candidate/shortcut strip blur protection.
        expect("0 dp is not a docked soft keyboard", ImeRequest.isDockedSoftKeyboard(0f), false);
        expect("compact 56 dp candidate strip is not a docked soft keyboard", ImeRequest.isDockedSoftKeyboard(56f), false);
        expect("119.9 dp below threshold", ImeRequest.isDockedSoftKeyboard(119.9f), false);
        expect("120 dp at threshold is a docked soft keyboard", ImeRequest.isDockedSoftKeyboard(120f), true);
        expect("300 dp soft keyboard is docked", ImeRequest.isDockedSoftKeyboard(300f), true);
        expect("softKbShown true for docked soft keyboard without hw kb",
                ImeRequest.nextSoftKbShown(true, 280f, true, false), true);
        expect("softKbShown false for compact candidate strip without hw kb",
                ImeRequest.nextSoftKbShown(true, 56f, true, false), false);
        expect("softKbShown false when hw kb is attached even for tall inset",
                ImeRequest.nextSoftKbShown(true, 280f, true, true), false);
        expect("softKbShown false when field inactive",
                ImeRequest.nextSoftKbShown(true, 280f, false, false), false);
        expect("softKbShown false when IME hidden",
                ImeRequest.nextSoftKbShown(false, 280f, true, false), false);
        // Blur only when a previously shown docked soft keyboard hides with no hardware keyboard attached.
        expect("docked soft keyboard hide blurs active field",
                ImeRequest.shouldBlurOnImeHide(true, false, true, false, true, 1, false), true);
        expect("compact candidate strip hide (wasSoftKbShown=false) does not blur",
                ImeRequest.shouldBlurOnImeHide(false, false, true, false, true, 1, false), false);
        expect("hide with hardware keyboard attached does not blur",
                ImeRequest.shouldBlurOnImeHide(true, false, true, false, true, 1, true), false);
        expect("still shown does not blur",
                ImeRequest.shouldBlurOnImeHide(true, true, true, false, true, 1, false), false);
        expect("awaited keyboard does not blur",
                ImeRequest.shouldBlurOnImeHide(true, false, true, true, true, 1, false), false);
        expect("unfocused window does not blur",
                ImeRequest.shouldBlurOnImeHide(true, false, true, false, false, 1, false), false);
        expect("zero epoch does not blur",
                ImeRequest.shouldBlurOnImeHide(true, false, true, false, true, 0, false), false);
        expect("inactive field does not blur",
                ImeRequest.shouldBlurOnImeHide(true, false, false, false, true, 1, false), false);
        if (failures != 0) throw new AssertionError(failures + " IME request test(s) failed");
        System.out.println("IME request tests passed");
    }
}
