package dev.invar;

/**
 * Pure sanitization for Android {@code BackEvent} fields delivered to {@code OnBackAnimationCallback}.
 * Some vendor builds report non-finite {@code touchX}, out-of-range {@code progress}, {@code EDGE_NONE},
 * or an inverted {@code swipeEdge} for a swipe clearly starting on the opposite screen edge, or deliver
 * {@code onBackProgressed} without a preceding {@code onBackStarted}.
 */
final class BackEventSanitizer {
    private BackEventSanitizer() {}

    static final int EDGE_LEFT = 0;
    static final int EDGE_RIGHT = 1;
    /** Cooldown after a completed/cancelled gesture to ignore trailing out-of-order onBackProgressed callbacks. */
    static final long TRAILING_PROGRESS_GUARD_NS = 250_000_000L;

    /** Finite pixel coordinate, or {@code 0f} when non-finite ({@code NaN}/infinity). */
    static float sanitizeCoord(float v) {
        return Float.isFinite(v) ? v : 0f;
    }

    /** Finite normalized progress clamped to {@code [0f, 1f]}. */
    static float sanitizeProgress(float p) {
        if (!Float.isFinite(p)) return 0f;
        if (p < 0f) return 0f;
        if (p > 1f) return 1f;
        return p;
    }

    /**
     * Resolves swipe edge ({@code 0} left, {@code 1} right) from the system {@code rawEdge} and initial
     * {@code rawX} (against {@code viewWidth}; assumes full-width or near-edge alignment where a swipe within
     * the outer 25% of {@code viewWidth} unambiguously identifies the opposite edge). Corrects {@code EDGE_NONE} /
     * unknown edges and clearly inverted edges (e.g. {@code EDGE_RIGHT} with {@code rawX < 25%} of view width).
     */
    static int resolveEdge(int rawEdge, float rawX, int viewWidth) {
        int edge = rawEdge == EDGE_RIGHT ? 1 : 0;
        if (Float.isFinite(rawX) && viewWidth > 0) {
            if (rawEdge != EDGE_LEFT && rawEdge != EDGE_RIGHT) {
                return rawX > viewWidth * 0.5f ? 1 : 0;
            }
            if (edge == 1 && rawX < viewWidth * 0.25f) return 0;
            if (edge == 0 && rawX > viewWidth * 0.75f) return 1;
        }
        return edge;
    }

    /**
     * Whether an {@code onBackProgressed} event arriving while no gesture is active should synthesize
     * an initial start step (guards against vendors that omit {@code onBackStarted}, while rejecting
     * trailing progress events fired immediately after {@code onBackInvoked}/{@code onBackCancelled}).
     */
    static boolean shouldSynthesizeStart(boolean active, float progress, long nowNs, long lastEndedNs) {
        if (active) return false;
        if (progress >= 0.99f) return false;
        if (lastEndedNs != 0L && (nowNs - lastEndedNs) < TRAILING_PROGRESS_GUARD_NS) return false;
        return true;
    }
}
