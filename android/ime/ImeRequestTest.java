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
        if (failures != 0) throw new AssertionError(failures + " IME request test(s) failed");
        System.out.println("IME request tests passed");
    }
}
