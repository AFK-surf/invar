package dev.invar;

/**
 * Thread-safe generation-guarded state machine for {@link NativeViews} frame grabs
 * ({@code grab}, {@code grabShown}, {@code grabPage}, and {@code case 23} cancel).
 *
 * <p>All state transitions are synchronized so the main thread (grab start, cancel,
 * close, and {@code Host.main.post} commit), the app thread ({@code text}/{@code still}),
 * and background worker/GL threads ({@link #isCurrent(int)} fast-skip) observe a single
 * consistent ordering with zero check-then-act races.</p>
 */
final class GrabState {
    private static final byte[] EMPTY = new byte[0];

    private byte[] still = EMPTY;
    private int stillState; // 0 none asked, 1 grabbing, 2 ready, -1 failed
    private int grabGen;
    private boolean closed;

    synchronized int begin() {
        stillState = 1;
        still = EMPTY;
        return ++grabGen;
    }

    synchronized void cancel() {
        if (stillState == 1) {
            grabGen++;
            stillState = 0;
        }
    }

    synchronized void close() {
        closed = true;
        grabGen++;
    }

    synchronized boolean isCurrent(int gen) {
        return !closed && gen == grabGen;
    }

    /**
     * Commit a completed grab on the main thread.
     *
     * @return {@code 1} if published as ready, {@code -1} if published as failed,
     *         or {@code 0} if superseded by cancel/newer grab/close (caller must NOT notify).
     */
    synchronized int commit(int gen, byte[] bytes) {
        if (closed || gen != grabGen) return 0;
        if (bytes != null) {
            still = bytes;
            stillState = 2;
            return 1;
        }
        still = EMPTY;
        stillState = -1;
        return -1;
    }

    synchronized int state() {
        return stillState;
    }

    synchronized byte[] takeStill() {
        byte[] b = still;
        still = EMPTY;
        if (stillState == 2) stillState = 0;
        return b;
    }
}
