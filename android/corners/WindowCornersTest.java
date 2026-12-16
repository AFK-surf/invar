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
        WindowCorners.Told told = new WindowCorners.Told();
        WindowCorners c = new WindowCorners();
        check(is(c.measured(new int[] {N, N, N, N}, 0, 0, 0, 0, 3f, true, told), 0, 0, 0, 0), "first: told even when all square");
        check(c.measured(new int[] {N, N, N, N}, 0, 0, 0, 0, 3f, true, told) == null, "the same: not told");
        check(c.measured(new int[] {0, -3, N, 0}, 0, 0, 0, 0, 3f, true, told) == null, "other ways of none: not told");
        check(is(c.measured(new int[] {30, 60, 90, 120}, 0, 0, 0, 0, 3f, true, told), 10, 20, 30, 40), "rounded: told");
        check(c.measured(new int[] {30, 60, 90, 120}, 0, 0, 0, 0, 3f, true, told) == null, "the same again: not told");
        check(is(c.measured(new int[] {30, 60, 93, 120}, 0, 0, 0, 0, 3f, true, told), 10, 20, 31, 40), "one corner changed: told");
        check(is(c.measured(new int[] {30, 60, 93, 120}, 0, 72, 0, 0, 3f, true, told), 0, 0, 31, 40), "bars kept out: told");
        check(is(c.measured(new int[] {30, 60, 93, 120}, 0, 0, 0, 0, 3f, true, told), 10, 20, 31, 40), "edge to edge again: told");

        // the soft keyboard up (the view's foot lifted off the screen's bottom by it) and down: top corners kept
        WindowCorners.Told kt = new WindowCorners.Told();
        WindowCorners kb = new WindowCorners();
        int[] round = {120, 120, 120, 120};
        check(kb.imeAt(900, true, kt) == null, "keyboard before any insets: nothing to tell");
        check(kb.imeAt(0, true, kt) == null, "and gone again: nothing");
        check(is(kb.measured(round, 0, 0, 0, 0, 3f, true, kt), 40, 40, 40, 40), "keyboard down: all four");
        check(is(kb.imeAt(900, true, kt), 40, 40, 0, 0), "keyboard up: bottom corners none");
        check(kb.imeAt(600, true, kt) == null, "keyboard moving, still up: not told again");
        check(kb.measured(round, 0, 0, 0, 0, 3f, true, kt) == null && kb.ime() == 600,
                "insets again while up: the keyboard still counted, nothing changed");
        check(is(kb.imeAt(0, true, kt), 40, 40, 40, 40), "keyboard down again: bottom back");

        // the keyboard of the host's view (B) and a late keyboard of the one behind it (A), interleaved: A's own,
        // telling nothing, B's corners and keyboard its own
        WindowCorners.Told it = new WindowCorners.Told();
        WindowCorners ia = new WindowCorners(), ib = new WindowCorners();
        ia.measured(round, 0, 0, 0, 0, 3f, false, it);
        check(is(ib.measured(round, 0, 0, 0, 0, 3f, true, it), 40, 40, 40, 40), "B the host's: its four");
        check(is(ib.imeAt(900, true, it), 40, 40, 0, 0), "B's keyboard up: its bottom corners none");
        check(ia.imeAt(0, false, it) == null && ia.imeAt(500, false, it) == null && ia.imeAt(0, false, it) == null,
                "A behind B, its keyboard late: tells nothing");
        check(ib.ime() == 900, "B's keyboard still B's");
        check(is(ib.imeAt(0, true, it), 40, 40, 40, 40), "B's keyboard down: its bottom corners back");

        // two activities' views (the app's own, not edge to edge, and one over another app, edge to edge) handing the
        // host back and forth: the one that is the host's tells its own, what the other said put right as it comes back
        WindowCorners.Told shared = new WindowCorners.Told();
        WindowCorners a = new WindowCorners(), b = new WindowCorners();
        java.util.List<Double> seq = new java.util.ArrayList<>();
        double[] t;
        // A measured while the host's: bars kept out of it, all square
        t = a.measured(round, 0, 72, 0, 48, 3f, true, shared);
        if (t != null) seq.add(t[0]);
        // B made the host's (resumed), measured edge to edge
        t = b.owned(shared);
        check(t == null, "B nothing measured yet: nothing told");
        t = b.measured(round, 0, 0, 0, 0, 3f, true, shared);
        if (t != null) seq.add(t[0]);
        // A's insets again, late, while B is the host's: kept, not told
        t = a.measured(round, 0, 72, 0, 48, 3f, false, shared);
        check(t == null, "A behind B: its late insets tell nothing");
        t = a.measured(round, 0, 0, 0, 0, 3f, false, shared);
        check(t == null, "A behind B: even a change tells nothing");
        t = a.measured(round, 0, 72, 0, 48, 3f, false, shared);
        // A the host's again: its own told, though its last insets were the same as it measured before
        t = a.owned(shared);
        if (t != null) seq.add(t[0]);
        check(seq.size() == 3 && seq.get(0) == 0.0 && seq.get(1) == 40.0 && seq.get(2) == 0.0,
                "told in order 0, 40, 0: " + seq);
        check(a.owned(shared) == null, "A the host's again, nothing changed: not told twice");
        // B back as the host's: its 40 told again
        check(is(b.owned(shared), 40, 40, 40, 40), "B again: its own told");

        // Android can keep the same pixel radii and insets through a density-only change.
        check(is(b.rescale(2f, true, shared), 60, 60, 60, 60), "new density republished at the same pixel radii");
        check(b.measured(round, 0, 0, 0, 0, 2f, true, shared) == null, "insets redispatch is idempotent");
        check(b.rescale(4f, false, shared) == null, "inactive view keeps its change private");
        check(is(b.owned(shared), 30, 30, 30, 30), "activation republishes corners at the new density");

        if (failed > 0) {
            System.err.println("WindowCornersTest: " + failed + " failed");
            System.exit(1);
        }
        System.out.println("WindowCornersTest: all passed");
    }
}
