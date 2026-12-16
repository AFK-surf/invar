package dev.invar;

/**
 * The screen's own rounded corners where the app's view reaches them (@hostapi.display_corner_at), told to
 * the C side as they change (MainActivity: Native.windowCorners). In the corner rule's order, as iOS says them: 0 top
 * left, 1 top right, 2 bottom right, 3 bottom left. The radii come from WindowInsets.getRoundedCorner (Android 12, API
 * 31, and later), in pixels, {@link #NONE} for a corner the system says none of (a square screen, a window not at that
 * corner of the screen: split screen, free-form) or before Android 12. Pure: no Android types, so it is tested on a
 * plain JDK.
 */
final class WindowCorners {
    /** A corner the system says no rounded corner of (getRoundedCorner's null). */
    static final int NONE = -1;

    /**
     * Radius {@code px} in dp at {@code density}: none (0) where there is no corner, no density, or what it comes to is not
     * a finite number above 0.
     */
    static double dp(int px, float density) {
        if (px <= 0 || !(density > 0f)) return 0.0;
        double v = px / (double) density;
        return Double.isFinite(v) && v > 0.0 ? v : 0.0;
    }

    /**
     * The four corners in dp from their radii {@code px} (top left, top right, bottom right, bottom left: NONE where
     * there is none), the view kept in from the window's edges by {@code left, top, right, bottom} pixels (the system
     * bars, where the app is not edge to edge; the soft keyboard at its foot): a corner whose either edge the view does
     * not reach is square to it.
     */
    static double[] of(int[] px, int left, int top, int right, int bottom, float density) {
        double[] out = new double[4];
        if (px == null || px.length < 4) return out;
        out[0] = left > 0 || top > 0 ? 0.0 : dp(px[0], density);
        out[1] = right > 0 || top > 0 ? 0.0 : dp(px[1], density);
        out[2] = right > 0 || bottom > 0 ? 0.0 : dp(px[2], density);
        out[3] = left > 0 || bottom > 0 ? 0.0 : dp(px[3], density);
        return out;
    }

    /**
     * What the C side was last told, in dp (one per process: the C side keeps one set of corners, whichever activity's
     * view is the host's). NaN before anything was. UI thread only.
     */
    static final class Told {
        private final double[] said = {Double.NaN, Double.NaN, Double.NaN, Double.NaN};

        /** {@code v} to tell now, or null where it is what was told last. */
        double[] offer(double[] v) {
            if (v == null) return null;
            boolean same = true;
            for (int k = 0; k < 4; k++) {
                if (Double.compare(v[k], said[k]) != 0) same = false;
            }
            if (same) return null;
            System.arraycopy(v, 0, said, 0, 4);
            return v.clone();
        }
    }

    /** The process's: what the C side holds now. */
    static final Told TOLD = new Told();

    /** This activity's view's corners as last measured, in dp; null before they were. */
    private double[] mine;

    /** What they were measured from as the insets last said: the radii (px), the view's margins, the density. */
    private int[] px;
    private int left, top, right, bottom;
    private float density;

    /** How far this activity's soft keyboard reaches over its view's foot (px), as its own insets last said. */
    private int ime;

    /** How far this activity's soft keyboard reaches over its view's foot (px). */
    int ime() {
        return ime;
    }

    /**
     * The corners measured anew (as {@link #of}, the view's foot lifted off the screen's bottom by its keyboard as last
     * said) and kept as this view's; told ({@code told}) only where this view is the host's ({@code active}: a view
     * behind another, its insets late, tells nothing) and they differ from what was told last. Returns what to tell, or
     * null.
     */
    double[] measured(int[] px, int left, int top, int right, int bottom, float density, boolean active, Told told) {
        this.px = px;
        this.left = left;
        this.top = top;
        this.right = right;
        this.bottom = bottom;
        this.density = density;
        return again(active, told);
    }

    /** The same pixel geometry expressed at the new density, before insets have been dispatched again. */
    double[] rescale(float density, boolean active, Told told) {
        this.density = density;
        return again(active, told);
    }

    /**
     * This activity's keyboard now {@code over} px over its view's foot (its own insets: another activity's keyboard is
     * not this one's); where it came up or went (over the foot or not), the corners again, told as {@link #measured}.
     * Returns what to tell, or null.
     */
    double[] imeAt(int over, boolean active, Told told) {
        boolean lifted = (over > 0) != (ime > 0);
        ime = over;
        return lifted ? again(active, told) : null;
    }

    /** The corners again from what they were last measured from (nothing before they were): as {@link #measured}. */
    private double[] again(boolean active, Told told) {
        if (px == null) return null;
        mine = of(px, left, top, right, bottom + Math.max(0, ime), density);
        return active ? told.offer(mine) : null;
    }

    /**
     * This view the host's again (resumed, or taken back from another activity's): its own corners, as last measured,
     * where they differ from what another view's told. Returns what to tell, or null.
     */
    double[] owned(Told told) {
        return told.offer(mine);
    }
}
