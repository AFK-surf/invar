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
        check(OrientationState.wantsPortraitLock(360, 1080, 2400, 3f, false), "phone or outer screen");
        check(!OrientationState.wantsPortraitLock(360, 2208, 1840, 2.5f, false),
                "unfolded display releases portrait despite a letterboxed configuration");
        check(!OrientationState.wantsPortraitLock(360, 1080, 2400, 3f, true),
                "vertical fold reported before maximum bounds change");
        check(OrientationState.wantsPortraitLock(412, 1236, 2640, 3f, false),
                "a horizontal fold on a narrow display keeps portrait");
        check(OrientationState.wantsPortraitLock(720, 1080, 2400, 3f, false),
                "back on outer screen before configuration catches up");
        check(!OrientationState.wantsPortraitLock(400, 1200, 1920, 2f, false),
                "tablet split window at exactly 600 dp");
        check(OrientationState.wantsPortraitLock(600, 1920, 1199, 2f, false),
                "short side just below 600 dp");
        check(OrientationState.wantsPortraitLock(599, 0, 1920, 2f, false), "missing width falls back to 599 dp");
        check(!OrientationState.wantsPortraitLock(600, 1080, -1, 3f, false), "invalid height uses configuration");
        for (float d : new float[] {0f, -1f, Float.NaN, Float.POSITIVE_INFINITY, Float.NEGATIVE_INFINITY}) {
            check(OrientationState.wantsPortraitLock(360, 1600, 2560, d, false), "phone fallback at density " + d);
            check(!OrientationState.wantsPortraitLock(600, 1080, 2400, d, false), "tablet fallback at density " + d);
        }
        check(!OrientationState.wantsPortraitLock(360, 0, 0, Float.NaN, true), "vertical fold overrides missing metrics");

        // Default follows device upright rule.
        OrientationState s = new OrientationState();
        check(!s.sideways(), "default sideways false");
        check(!s.turnable(), "default turnable false");
        check(!s.hidesSystemBars(false), "default bars visible");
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
        check(!s.hidesSystemBars(true), "over does not hide system bars when sideways and turnable");
        eq(s.modeFor(false), OrientationState.MODE_SIDEWAYS, "non-over keeps MODE_SIDEWAYS");
        check(s.hidesSystemBars(false), "non-over hides system bars when sideways");

        // Turning turnable off while sideways keeps MODE_SIDEWAYS for MainActivity and MODE_KEEP for OverActivity.
        s.setTurnable(false);
        eq(s.mode(), OrientationState.MODE_SIDEWAYS, "turnable false keeps MODE_SIDEWAYS");
        eq(s.modeFor(true), OrientationState.MODE_KEEP, "over keeps orientation when sideways only");
        check(!s.hidesSystemBars(true), "over does not hide system bars when sideways only");
        check(s.hidesSystemBars(false), "non-over hides system bars when sideways only");

        // Exiting sideways with turnable true restores MODE_USER (and bars are not hidden).
        s.setTurnable(true);
        s.setSideways(false);
        eq(s.mode(), OrientationState.MODE_USER, "exiting sideways falls back to MODE_USER");
        eq(s.modeFor(true), OrientationState.MODE_USER, "over follows turnable when sideways off");
        check(!s.hidesSystemBars(false), "non-over does not hide system bars when sideways off");
        check(!s.hidesSystemBars(true), "over does not hide system bars when sideways off");

        // Exiting turnable restores MODE_UPRIGHT.
        s.setTurnable(false);
        eq(s.mode(), OrientationState.MODE_UPRIGHT, "exiting turnable restores MODE_UPRIGHT");
        eq(s.modeFor(true), OrientationState.MODE_UPRIGHT, "over follows upright when sideways and turnable off");

        // setSideways(true) then setSideways(false) before Activity -> MODE_UPRIGHT.
        s.setSideways(true);
        s.setSideways(false);
        eq(s.mode(), OrientationState.MODE_UPRIGHT, "sideways toggled off restores MODE_UPRIGHT");

        // An explicit request before attach survives rotation policy changes and window recreation.
        s.setSystemBarsHidden(true);
        s.setSystemBarsHidden(false);
        check(!s.hidesSystemBars(false), "withdraw immersion before attach");
        s.setSystemBarsHidden(true);
        check(s.hidesSystemBars(false), "portrait immersion before attach");
        eq(s.mode(), OrientationState.MODE_UPRIGHT, "immersion does not force landscape");
        check(!s.hidesSystemBars(true), "share sheet ignores explicit immersion");
        s.setTurnable(true);
        eq(s.mode(), OrientationState.MODE_USER, "immersion allows user rotation");
        s.setSideways(true);
        s.setSideways(false);
        check(s.hidesSystemBars(false), "leaving landscape preserves explicit immersion");
        s.setSideways(true);
        s.setSystemBarsHidden(false);
        check(s.hidesSystemBars(false), "clearing immersion keeps landscape bars hidden");
        check(!s.hidesSystemBars(true), "share sheet ignores landscape immersion");
        s.setSideways(false);
        check(!s.hidesSystemBars(false), "last request cleared restores bars");
        eq(s.mode(), OrientationState.MODE_USER, "restoring bars preserves user rotation");

        if (failed > 0) {
            System.err.println("OrientationStateTest: " + failed + " failed");
            System.exit(1);
        }
        System.out.println("OrientationStateTest: ok");
    }
}
