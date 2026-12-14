package dev.invar;

/**
 * The screen's corners told to the app (WindowCorners): in the corner rule's order, in dp, none where the system says
 * none or the view does not reach the corner, and told again only as they change.
 */
public final class WindowCornersTest {
    private static int failed;

    private static void check(boolean ok, String what) {
        if (ok) return;
        failed++;
        StackTraceElement at = new Throwable().getStackTrace()[1];
        System.err.println("WindowCornersTest.java:" + at.getLineNumber() + ": failed: " + what);
    }

    private static boolean is(double[] got, double tl, double tr, double br, double bl) {
        return got != null && got.length == 4 && got[0] == tl && got[1] == tr && got[2] == br && got[3] == bl;
    }

    public static void main(String[] args) {
        final int N = WindowCorners.NONE;
        // dp: px over density; none for no corner, no density, or nothing above 0
        check(WindowCorners.dp(105, 2.625f) == 40.0, "105 px at 2.625 is 40 dp");
        check(WindowCorners.dp(0, 3f) == 0.0, "0 px");
        check(WindowCorners.dp(N, 3f) == 0.0, "no corner");
        check(WindowCorners.dp(-7, 3f) == 0.0, "negative px");
        check(WindowCorners.dp(90, 0f) == 0.0, "no density");
        check(WindowCorners.dp(90, -1f) == 0.0, "negative density");
        check(WindowCorners.dp(90, Float.NaN) == 0.0, "NaN density");

        // order: top left, top right, bottom right, bottom left, each its own
        check(is(WindowCorners.of(new int[] {30, 60, 90, 120}, 0, 0, 0, 0, 3f), 10, 20, 30, 40), "order kept");
        // a corner the system says none of (null: a split screen's window away from it)
        check(is(WindowCorners.of(new int[] {N, N, 90, 120}, 0, 0, 0, 0, 3f), 0, 0, 30, 40), "top half: no top corners");
        // before Android 12 / square screen: all none
        check(is(WindowCorners.of(new int[] {N, N, N, N}, 0, 0, 0, 0, 3f), 0, 0, 0, 0), "no corners at all");
        check(is(WindowCorners.of(null, 0, 0, 0, 0, 3f), 0, 0, 0, 0), "null radii");
        check(is(WindowCorners.of(new int[] {1, 2}, 0, 0, 0, 0, 3f), 0, 0, 0, 0), "short radii");
        // the view kept in from an edge (the bars, not edge to edge): the corners on that edge square to it
        check(is(WindowCorners.of(new int[] {30, 60, 90, 120}, 0, 72, 0, 0, 3f), 0, 0, 30, 40), "status bar kept out");
        check(is(WindowCorners.of(new int[] {30, 60, 90, 120}, 0, 0, 0, 48, 3f), 10, 20, 0, 0), "navigation bar kept out");
        check(is(WindowCorners.of(new int[] {30, 60, 90, 120}, 40, 0, 0, 0, 3f), 0, 20, 30, 0), "left cutout kept out");
        check(is(WindowCorners.of(new int[] {30, 60, 90, 120}, 0, 0, 40, 0, 3f), 10, 0, 0, 40), "right edge kept out");
        check(is(WindowCorners.of(new int[] {30, 60, 90, 120}, 1, 1, 1, 1, 3f), 0, 0, 0, 0), "kept in all round");

        // told once, again only as any changes
        WindowCorners c = new WindowCorners();
        check(is(c.next(new int[] {N, N, N, N}, 0, 0, 0, 0, 3f), 0, 0, 0, 0), "first: told even when all square");
        check(c.next(new int[] {N, N, N, N}, 0, 0, 0, 0, 3f) == null, "the same: not told");
        check(c.next(new int[] {0, -3, N, 0}, 0, 0, 0, 0, 3f) == null, "other ways of none: not told");
        check(is(c.next(new int[] {30, 60, 90, 120}, 0, 0, 0, 0, 3f), 10, 20, 30, 40), "rounded: told");
        check(c.next(new int[] {30, 60, 90, 120}, 0, 0, 0, 0, 3f) == null, "the same again: not told");
        check(is(c.next(new int[] {30, 60, 93, 120}, 0, 0, 0, 0, 3f), 10, 20, 31, 40), "one corner changed: told");
        check(is(c.next(new int[] {30, 60, 93, 120}, 0, 72, 0, 0, 3f), 0, 0, 31, 40), "bars kept out: told");
        check(is(c.next(new int[] {30, 60, 93, 120}, 0, 0, 0, 0, 3f), 10, 20, 31, 40), "edge to edge again: told");

        if (failed > 0) {
            System.err.println("WindowCornersTest: " + failed + " failed");
            System.exit(1);
        }
        System.out.println("WindowCornersTest: all passed");
    }
}
