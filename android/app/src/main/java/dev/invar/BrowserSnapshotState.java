package dev.invar;

import java.util.ArrayList;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Set;

/**
 * Pure-JDK state machine for one-shot browser viewport snapshots (`view_tell` 17).
 *
 * Parses and clamps snapshot requests (`"<req_id>:<max_dim>"`, `max_dim` in `[1, 1200]`),
 * computes aspect-preserving scaled dimensions, and guarantees every accepted request
 * emits a completion result at most once (including on view destruction or background-thread races).
 */
final class BrowserSnapshotState {
    static final int MAX_DIM_LIMIT = 1200;

    interface Sink {
        void emit(int reqId, byte[] pngBytes);
    }

    private final Set<Integer> pending = new LinkedHashSet<>();
    private boolean closed;

    static int clampMaxDim(int raw) {
        if (raw < 1) return 1;
        if (raw > MAX_DIM_LIMIT) return MAX_DIM_LIMIT;
        return raw;
    }

    /**
     * Parses `"<req_id>:<max_dim>"` where `<req_id>` is a positive 32-bit decimal integer
     * and `<max_dim>` is a non-negative 32-bit decimal integer (clamped to `[1, 1200]`).
     * Returns `new int[]{reqId, maxDim}` or `null` if malformed.
     */
    static int[] parseRequest(String text) {
        if (text == null || text.isEmpty()) return null;
        int sep = text.indexOf(':');
        if (sep <= 0 || sep + 1 >= text.length()) return null;
        if (text.indexOf(':', sep + 1) >= 0) return null;
        String lhs = text.substring(0, sep);
        String rhs = text.substring(sep + 1);
        if (lhs.length() > 10 || rhs.length() > 10) return null;
        long req = 0;
        for (int i = 0; i < lhs.length(); i++) {
            char c = lhs.charAt(i);
            if (c < '0' || c > '9') return null;
            req = req * 10 + (c - '0');
        }
        long dim = 0;
        for (int i = 0; i < rhs.length(); i++) {
            char c = rhs.charAt(i);
            if (c < '0' || c > '9') return null;
            dim = dim * 10 + (c - '0');
        }
        if (req < 1 || req > Integer.MAX_VALUE) return null;
        int clampedDim = dim > MAX_DIM_LIMIT ? MAX_DIM_LIMIT : clampMaxDim((int) dim);
        return new int[]{(int) req, clampedDim};
    }

    /**
     * Computes scaled output dimensions `(dstW, dstH)` preserving aspect ratio with
     * `max(dstW, dstH) <= clampMaxDim(maxDim)` and `dstW >= 1, dstH >= 1`.
     * Returns `null` if `srcW <= 0 || srcH <= 0`.
     */
    static int[] scaledSize(int srcW, int srcH, int maxDim) {
        if (srcW <= 0 || srcH <= 0) return null;
        int limit = clampMaxDim(maxDim);
        int longer = Math.max(srcW, srcH);
        if (longer <= limit) {
            return new int[]{srcW, srcH};
        }
        double ratio = (double) limit / (double) longer;
        int dw = (int) Math.round(srcW * ratio);
        int dh = (int) Math.round(srcH * ratio);
        if (dw < 1) dw = 1;
        if (dh < 1) dh = 1;
        if (dw > limit) dw = limit;
        if (dh > limit) dh = limit;
        return new int[]{dw, dh};
    }

    static String resultJson(int reqId, boolean ok) {
        return "{\"browser_snapshot\":{\"id\":" + reqId + ",\"ok\":" + (ok ? "true" : "false") + "}}";
    }

    /**
     * Registers `reqId` as in-flight. Returns `true` if capture should proceed, or `false` if the
     * view is already closed (in which case `sink.emit(reqId, null)` is invoked immediately).
     */
    boolean begin(int reqId, Sink sink) {
        if (reqId <= 0) return false;
        boolean rejected;
        synchronized (this) {
            if (closed) {
                rejected = true;
            } else {
                pending.add(reqId);
                rejected = false;
            }
        }
        if (rejected && sink != null) {
            sink.emit(reqId, null);
        }
        return !rejected;
    }

    /**
     * Completes an in-flight `reqId` with encoded `pngBytes` (or `null`/empty on failure).
     * Guarantees at-most-once delivery and suppresses late completions after `close()`.
     */
    void complete(int reqId, byte[] pngBytes, Sink sink) {
        boolean shouldEmit;
        synchronized (this) {
            shouldEmit = !closed && pending.remove(reqId);
        }
        if (shouldEmit && sink != null) {
            byte[] payload = (pngBytes != null && pngBytes.length > 0) ? pngBytes : null;
            sink.emit(reqId, payload);
        }
    }

    /**
     * Marks the view closed and drains every remaining in-flight request with `null`.
     */
    void close(Sink sink) {
        List<Integer> cancelled;
        synchronized (this) {
            if (closed) return;
            closed = true;
            if (pending.isEmpty()) return;
            cancelled = new ArrayList<>(pending);
            pending.clear();
        }
        if (sink != null) {
            for (int reqId : cancelled) {
                sink.emit(reqId, null);
            }
        }
    }

    synchronized boolean isClosed() {
        return closed;
    }

    synchronized int pendingCount() {
        return pending.size();
    }
}
