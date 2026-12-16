package dev.invar;

/**
 * Pure-Java generation-owned scheduler for Android host self-drive ({@code @hostapi.self_drive}).
 *
 * <p>Every scheduling slot (in-flight Choreographer callback, pending GL draw, deferred arm after {@code handOver})
 * carries a monotonic generation {@code gen}. Stale callbacks, aborts, or cancellations from an older generation
 * never block, clear, or mutate a newer generation's state.
 */
final class DriveScheduler {
    static final class Pending {
        final long gen;
        final long vsyncNs;
        final long showsNs;

        Pending(long gen, long vsyncNs, long showsNs) {
            this.gen = gen;
            this.vsyncNs = vsyncNs;
            this.showsNs = showsNs;
        }
    }

    private final Object lock = new Object();
    private long gen;
    private long armAfterHandOverGen;
    private long scheduledGen;
    private long pendingGen;
    private long pendingEndWakeGen;
    private long pendingVsyncNs;
    private long pendingShowsNs;

    /**
     * Starts a new self-drive generation bound to native {@code nativeGen} (&gt; 0). When {@code inFrame} is true,
     * defers Choreographer posting until {@link #afterHandOver(boolean)} runs on the app thread; otherwise reserves
     * scheduling immediately and returns {@code nativeGen} to post.
     */
    long start(boolean inFrame, long nativeGen) {
        synchronized (lock) {
            gen = nativeGen;
            pendingGen = 0L;
            pendingEndWakeGen = 0L;
            if (inFrame) {
                armAfterHandOverGen = nativeGen;
                return 0L;
            }
            armAfterHandOverGen = 0L;
            scheduledGen = nativeGen;
            return nativeGen;
        }
    }

    /**
     * Called on the app thread right after {@code handOver(...)}. Returns the generation (&gt; 0) to post to
     * Choreographer if a deferred start is still current and active, or 0 if nothing should be posted.
     */
    long afterHandOver(boolean active) {
        synchronized (lock) {
            if (armAfterHandOverGen == 0L) return 0L;
            long g = armAfterHandOverGen;
            armAfterHandOverGen = 0L;
            if (!active || g != gen || scheduledGen == g) return 0L;
            scheduledGen = g;
            return g;
        }
    }

    /**
     * Ends the current self-drive generation and clears {@code gen} (0 = none active) so any in-flight callbacks
     * become stale. Returns the stopped generation so callers can scope main-thread callback removal strictly to it.
     */
    long stop() {
        synchronized (lock) {
            long prev = gen;
            gen = 0L;
            armAfterHandOverGen = 0L;
            scheduledGen = 0L;
            pendingGen = 0L;
            pendingEndWakeGen = 0L;
            return prev;
        }
    }

    /**
     * Releases the scheduled slot only if {@code postGen} is still the active scheduled generation (e.g. when a
     * main-thread post aborts because the view paused or detached). Never clears a newer generation's slot.
     */
    void abortPost(long postGen) {
        synchronized (lock) {
            if (scheduledGen == postGen) scheduledGen = 0L;
        }
    }

    /**
     * Handles a Choreographer vsync callback for {@code cbGen} on the main thread.
     *
     * @return 0 to ignore (stale or inactive), 1 to call {@code requestRender()} for GL self-drive,
     *         or 2 to stop native self-drive because the app wants a frame.
     */
    int onVsync(long cbGen, long frameTimeNs, long showsNs, boolean active, boolean appWanted) {
        synchronized (lock) {
            if (cbGen != gen) return 0;
            if (scheduledGen == cbGen) scheduledGen = 0L;
            if (!active) return 0;
            if (appWanted) {
                gen = 0L;
                pendingGen = 0L;
                return 2;
            }
            pendingGen = cbGen;
            pendingVsyncNs = frameTimeNs;
            pendingShowsNs = showsNs;
            return 1;
        }
    }

    /**
     * Called on the GL thread after consuming and drawing an app frame ({@code t.took == true}). Clears any
     * coalesced pending self-drive frame, and if self-drive is still active for the current generation with no
     * Choreographer callback scheduled, reserves the slot and returns {@code gen} (&gt; 0) to re-post.
     */
    long onAppFrameDrawn(boolean active, boolean appWanted) {
        synchronized (lock) {
            pendingGen = 0L;
            if (!active || appWanted || gen == 0L) return 0L;
            if (armAfterHandOverGen == gen) return 0L;
            if (scheduledGen == gen) return 0L;
            scheduledGen = gen;
            return gen;
        }
    }

    /** Called on the GL thread when no app frame was taken; returns the pending self-drive frame if current, else null. */
    Pending takePending() {
        synchronized (lock) {
            if (pendingGen == 0L || pendingGen != gen) {
                pendingGen = 0L;
                return null;
            }
            long g = pendingGen;
            pendingGen = 0L;
            return new Pending(g, pendingVsyncNs, pendingShowsNs);
        }
    }

    /**
     * Called on the GL thread right after {@code Native.drawDrive} drew a frame for {@code drawnGen}.
     * Returns {@code gen} (&gt; 0) to schedule the next Choreographer vsync if still current and active.
     */
    long afterDriveDrawn(long drawnGen, boolean active, boolean appWanted) {
        synchronized (lock) {
            if (!active || appWanted || drawnGen != gen) return 0L;
            if (scheduledGen == gen) return 0L;
            scheduledGen = gen;
            return gen;
        }
    }

    /**
     * Called on the GL thread after {@code Native.drawDrive} returns 0 (ended/OOM) for {@code endedGen}.
     * Records a generation-bound settling wake if {@code endedGen} is still current; the caller posts
     * {@link #consumeEndWake(long)} to the app thread so it serializes with {@code frameOnApp()}.
     */
    boolean requestEndWake(long endedGen) {
        synchronized (lock) {
            if (gen != endedGen || endedGen == 0L) return false;
            pendingEndWakeGen = endedGen;
            return true;
        }
    }

    /**
     * Called on the app thread (serialized with {@code frameOnApp()}). Returns true iff {@code endedGen}'s
     * settling wake has not been superseded by an intervening app frame or newer handover, clearing {@code gen}.
     */
    boolean consumeEndWake(long endedGen) {
        synchronized (lock) {
            if (gen != endedGen || pendingEndWakeGen != endedGen || endedGen == 0L) return false;
            gen = 0L;
            armAfterHandOverGen = 0L;
            scheduledGen = 0L;
            pendingGen = 0L;
            pendingEndWakeGen = 0L;
            return true;
        }
    }

    long currentGen() {
        synchronized (lock) {
            return gen;
        }
    }
}
