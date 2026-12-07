package dev.invar;

/** Unit tests for {@link BackEventSanitizer}. */
public final class BackEventSanitizerTest {
    private static int failed;

    private static void checkInt(int got, int want, String what) {
        if (got == want) return;
        failed++;
        StackTraceElement at = new Throwable().getStackTrace()[1];
        System.err.println("BackEventSanitizerTest.java:" + at.getLineNumber() + ": failed: " + what + ": got " + got + ", want " + want);
    }

    private static void checkFloat(float got, float want, String what) {
        if (Float.compare(got, want) == 0) return;
        failed++;
        StackTraceElement at = new Throwable().getStackTrace()[1];
        System.err.println("BackEventSanitizerTest.java:" + at.getLineNumber() + ": failed: " + what + ": got " + got + ", want " + want);
    }

    private static void checkBool(boolean got, boolean want, String what) {
        if (got == want) return;
        failed++;
        StackTraceElement at = new Throwable().getStackTrace()[1];
        System.err.println("BackEventSanitizerTest.java:" + at.getLineNumber() + ": failed: " + what + ": got " + got + ", want " + want);
    }

    public static void main(String[] args) {
        // Normal left and right edge swipes
        checkInt(BackEventSanitizer.resolveEdge(BackEventSanitizer.EDGE_LEFT, 24f, 1080), 0, "normal left edge");
        checkInt(BackEventSanitizer.resolveEdge(BackEventSanitizer.EDGE_RIGHT, 1056f, 1080), 1, "normal right edge");
        // Mid-screen start preserves reported edge
        checkInt(BackEventSanitizer.resolveEdge(BackEventSanitizer.EDGE_LEFT, 500f, 1080), 0, "mid-screen left kept");
        checkInt(BackEventSanitizer.resolveEdge(BackEventSanitizer.EDGE_RIGHT, 580f, 1080), 1, "mid-screen right kept");
        // Inverted vendor swipeEdge corrected by unambiguous touchX
        checkInt(BackEventSanitizer.resolveEdge(BackEventSanitizer.EDGE_RIGHT, 18f, 1080), 0, "inverted EDGE_RIGHT at left edge corrected");
        checkInt(BackEventSanitizer.resolveEdge(BackEventSanitizer.EDGE_LEFT, 1060f, 1080), 1, "inverted EDGE_LEFT at right edge corrected");
        // EDGE_NONE (2) inferred from touchX side
        checkInt(BackEventSanitizer.resolveEdge(2, 30f, 1080), 0, "EDGE_NONE on left half -> 0");
        checkInt(BackEventSanitizer.resolveEdge(2, 950f, 1080), 1, "EDGE_NONE on right half -> 1");
        // Non-finite touchX or zero viewWidth falls back to rawEdge
        checkInt(BackEventSanitizer.resolveEdge(BackEventSanitizer.EDGE_RIGHT, Float.NaN, 1080), 1, "NaN touchX preserves EDGE_RIGHT");
        checkInt(BackEventSanitizer.resolveEdge(BackEventSanitizer.EDGE_LEFT, Float.NaN, 1080), 0, "NaN touchX preserves EDGE_LEFT");
        checkInt(BackEventSanitizer.resolveEdge(BackEventSanitizer.EDGE_RIGHT, 10f, 0), 1, "zero width preserves rawEdge");

        // Coordinate & progress sanitization
        checkFloat(BackEventSanitizer.sanitizeCoord(123.5f), 123.5f, "finite coord");
        checkFloat(BackEventSanitizer.sanitizeCoord(Float.NaN), 0f, "NaN coord -> 0");
        checkFloat(BackEventSanitizer.sanitizeCoord(Float.POSITIVE_INFINITY), 0f, "Inf coord -> 0");
        checkFloat(BackEventSanitizer.sanitizeProgress(0.4f), 0.4f, "valid progress");
        checkFloat(BackEventSanitizer.sanitizeProgress(-0.2f), 0f, "negative progress clamped");
        checkFloat(BackEventSanitizer.sanitizeProgress(1.5f), 1f, "progress > 1 clamped");
        checkFloat(BackEventSanitizer.sanitizeProgress(Float.NaN), 0f, "NaN progress -> 0");

        // Synthesizing missing onBackStarted while rejecting trailing post-end progress
        long t0 = 1_000_000_000L;
        checkBool(BackEventSanitizer.shouldSynthesizeStart(false, 0.15f, t0, 0L), true, "missing start synthesized");
        checkBool(BackEventSanitizer.shouldSynthesizeStart(true, 0.15f, t0, 0L), false, "already active does not synthesize");
        checkBool(BackEventSanitizer.shouldSynthesizeStart(false, 1.0f, t0, 0L), false, "saturated progress does not synthesize");
        checkBool(BackEventSanitizer.shouldSynthesizeStart(false, 0.2f, t0 + 16_000_000L, t0), false, "trailing progress within 250ms ignored");
        checkBool(BackEventSanitizer.shouldSynthesizeStart(false, 0.2f, t0 + 300_000_000L, t0), true, "new gesture after 250ms synthesized");

        if (failed > 0) {
            System.err.println("BackEventSanitizerTest: " + failed + " failed");
            System.exit(1);
        }
        System.out.println("BackEventSanitizerTest: ok");
    }
}
