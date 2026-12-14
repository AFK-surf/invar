package dev.invar;

/**
 * The screen's own rounded corners where the app's view reaches them (@hostapi.window_corner_at, window_corner), told to
 * the C side as they change (MainActivity: Native.windowCorners). In the corner rule's order, as iOS says them: 0 top
 * left, 1 top right, 2 bottom right, 3 bottom left. The radii come from WindowInsets.getRoundedCorner (Android 12, API
 * 31, and later), in pixels, {@link #NONE} for a corner the system says none of (a square screen, a window not at that
 * corner of the screen: split screen, free-form) or before Android 12. Pure: no Android types, so it is tested on a
 * plain JDK.
 */
final class WindowCorners {
    /** A corner the system says no rounded corner of (getRoundedCorner's null). */
    static final int NONE = -1;

    /** What was last told, in dp; NaN before anything was. */
    private final double[] said = {Double.NaN, Double.NaN, Double.NaN, Double.NaN};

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
     * bars, where the app is not edge to edge): a corner whose either edge the view does not reach is square to it.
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
     * The four to tell now (as {@link #of}), or null where they are what was told last: nothing to cross into C for.
     */
    double[] next(int[] px, int left, int top, int right, int bottom, float density) {
        double[] v = of(px, left, top, right, bottom, density);
        boolean same = true;
        for (int k = 0; k < 4; k++) {
            if (Double.compare(v[k], said[k]) != 0) same = false;
        }
        if (same) return null;
        System.arraycopy(v, 0, said, 0, 4);
        return v;
    }
}
