package dev.invar;

/**
 * OrientationState pure-JDK tests: pre-Activity sideways/turnable overrides, toggle cancellation before attach,
 * precedence between sideways and turnable, and runtime transitions back to device upright policy.
 */
public final class OrientationStateTest {
    private static int failed;

    private static void check(boolean ok, String what) {
        if (ok) return;
        failed++;
        StackTraceElement at = new Throwable().getStackTrace()[1];
        System.err.println("OrientationStateTest.java:" + at.getLineNumber() + ": failed: " + what);
    }

    private static void eq(int got, int want, String what) {
        check(got == want, what + ": got " + got + ", want " + want);
    }

    public static void main(String[] args) {
        // Default follows device upright rule.
        OrientationState s = new OrientationState();
        check(!s.sideways(), "default sideways false");
        check(!s.turnable(), "default turnable false");
        eq(s.mode(), OrientationState.MODE_UPRIGHT, "default mode");

        // setTurnable(true) before Activity -> MODE_USER.
        s.setTurnable(true);
        check(s.turnable(), "turnable cached true");
        eq(s.mode(), OrientationState.MODE_USER, "turnable yields MODE_USER");

        // setTurnable(true) then setTurnable(false) -> MODE_UPRIGHT.
        s.setTurnable(false);
        check(!s.turnable(), "turnable cleared");
        eq(s.mode(), OrientationState.MODE_UPRIGHT, "cleared turnable restores MODE_UPRIGHT");

        // setSideways(true) before Activity -> MODE_SIDEWAYS even when turnable is true.
        s.setTurnable(true);
        s.setSideways(true);
        check(s.sideways(), "sideways cached true");
        eq(s.mode(), OrientationState.MODE_SIDEWAYS, "sideways beats turnable");
        // Overlay (OverActivity) must not lock landscape or hide system bars when sideways is active.
        eq(s.modeFor(true), OrientationState.MODE_KEEP, "over keeps orientation when sideways and turnable");
        check(!s.hidesSidewaysBars(true), "over does not hide system bars when sideways and turnable");
        eq(s.modeFor(false), OrientationState.MODE_SIDEWAYS, "non-over keeps MODE_SIDEWAYS");
        check(s.hidesSidewaysBars(false), "non-over hides system bars when sideways");

        // Turning turnable off while sideways keeps MODE_SIDEWAYS for MainActivity and MODE_KEEP for OverActivity.
        s.setTurnable(false);
        eq(s.mode(), OrientationState.MODE_SIDEWAYS, "turnable false keeps MODE_SIDEWAYS");
        eq(s.modeFor(true), OrientationState.MODE_KEEP, "over keeps orientation when sideways only");
        check(!s.hidesSidewaysBars(true), "over does not hide system bars when sideways only");
        check(s.hidesSidewaysBars(false), "non-over hides system bars when sideways only");

        // Exiting sideways with turnable true restores MODE_USER (and bars are not hidden).
        s.setTurnable(true);
        s.setSideways(false);
        eq(s.mode(), OrientationState.MODE_USER, "exiting sideways falls back to MODE_USER");
        eq(s.modeFor(true), OrientationState.MODE_USER, "over follows turnable when sideways off");
        check(!s.hidesSidewaysBars(false), "non-over does not hide system bars when sideways off");
        check(!s.hidesSidewaysBars(true), "over does not hide system bars when sideways off");

        // Exiting turnable restores MODE_UPRIGHT.
        s.setTurnable(false);
        eq(s.mode(), OrientationState.MODE_UPRIGHT, "exiting turnable restores MODE_UPRIGHT");
        eq(s.modeFor(true), OrientationState.MODE_UPRIGHT, "over follows upright when sideways and turnable off");

        // setSideways(true) then setSideways(false) before Activity -> MODE_UPRIGHT.
        s.setSideways(true);
        s.setSideways(false);
        eq(s.mode(), OrientationState.MODE_UPRIGHT, "sideways toggled off restores MODE_UPRIGHT");

        if (failed > 0) {
            System.err.println("OrientationStateTest: " + failed + " failed");
            System.exit(1);
        }
        System.out.println("OrientationStateTest: ok");
    }
}
