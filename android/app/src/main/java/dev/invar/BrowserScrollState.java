package dev.invar;

/**
 * Per-browser native scroll coalescing, dragging-edge preservation, deduplication, and close suppression.
 * Pure JDK state machine so unit tests can exercise every edge case without an Android runtime.
 */
final class BrowserScrollState {
    interface Sink {
        void emit(double y, double contentHeight, double viewportHeight, boolean dragging);
        void scheduleFlush();
        void cancelFlush();
    }

    private boolean closed;
    private boolean touchDown;
    private boolean dragging;
    private boolean hasLast;
    private double lastY;
    private double lastCH;
    private double lastVH;
    private boolean lastDragging;
    private boolean pending;
    private double pendingY;
    private double pendingCH;
    private double pendingVH;
    private boolean pendingDragging;

    static double pxToScreenDp(double px, float density, float scale) {
        double d = density > 0f ? (double) density : 1.0;
        double s = scale > 0f ? (double) scale : 1.0;
        return px * s / d;
    }

    void onTouchDown() {
        if (closed) return;
        touchDown = true;
    }

    void onTouchEnd(double y, double contentHeight, double viewportHeight, Sink sink) {
        if (closed) return;
        touchDown = false;
        if (dragging) {
            dragging = false;
            onMetrics(y, contentHeight, viewportHeight, sink);
        }
    }

    void onScroll(double y, double contentHeight, double viewportHeight, Sink sink) {
        if (closed) return;
        if (touchDown && !dragging) {
            dragging = true;
        }
        onMetrics(y, contentHeight, viewportHeight, sink);
    }

    void flush(Sink sink) {
        if (closed || !pending) return;
        pending = false;
        if (hasLast && same(pendingY, pendingCH, pendingVH, pendingDragging)) return;
        hasLast = true;
        lastY = pendingY;
        lastCH = pendingCH;
        lastVH = pendingVH;
        lastDragging = pendingDragging;
        sink.emit(lastY, lastCH, lastVH, lastDragging);
    }

    void close(Sink sink) {
        closed = true;
        touchDown = false;
        dragging = false;
        pending = false;
        sink.cancelFlush();
    }

    private void onMetrics(double rawY, double rawCH, double rawVH, Sink sink) {
        double y = Double.isFinite(rawY) ? rawY : 0.0;
        double ch = Double.isFinite(rawCH) ? Math.max(0.0, rawCH) : 0.0;
        double vh = Double.isFinite(rawVH) ? Math.max(0.0, rawVH) : 0.0;
        // Dragging edge transitions emit immediately so start/end edges are never delayed or dropped.
        if (!hasLast || dragging != lastDragging) {
            pending = false;
            sink.cancelFlush();
            hasLast = true;
            lastY = y;
            lastCH = ch;
            lastVH = vh;
            lastDragging = dragging;
            sink.emit(y, ch, vh, dragging);
            return;
        }
        if (same(y, ch, vh, dragging)) {
            pending = false;
            sink.cancelFlush();
            return;
        }
        pendingY = y;
        pendingCH = ch;
        pendingVH = vh;
        pendingDragging = dragging;
        pending = true;
        sink.scheduleFlush();
    }

    private boolean same(double y, double ch, double vh, boolean d) {
        return Math.abs(y - lastY) < 1e-4
                && Math.abs(ch - lastCH) < 1e-4
                && Math.abs(vh - lastVH) < 1e-4
                && d == lastDragging;
    }
}
