package dev.invar;

import java.util.concurrent.ConcurrentLinkedQueue;
import java.util.function.Consumer;
import java.util.function.LongSupplier;

/**
 * Budgeted FIFO queue for decoded image texture uploads on the Android GL thread.
 * Pacing uploads across frames (draining after {@code eglSwapBuffers} or when idle)
 * prevents a burst of decoded gallery thumbnails from stalling an active spring animation.
 */
final class ImageUploadQueue {
    /** Active-animation window after a frame swap during which pre-draw drains defer to post-swap. */
    static final long ACTIVE_SWAP_WINDOW_NS = 35_000_000L;
    /** Minimum interval between consecutive idle upload slices (~1 vsync at 60 Hz). */
    static final long IDLE_SLICE_INTERVAL_NS = 14_000_000L;

    private final ConcurrentLinkedQueue<Runnable> queue = new ConcurrentLinkedQueue<>();

    /**
     * Returns whether an out-of-band (pre-draw / vsync) upload drain should defer instead of running
     * {@code texImage2D} before the next frame draws: always defer if a frame is already pending, if a
     * frame swapped recently (active animation — {@code finishSwap} owns the single per-frame slice),
     * or if an upload slice already ran within {@link #IDLE_SLICE_INTERVAL_NS}.
     */
    static boolean shouldDeferPreDraw(long nowNs, long lastSwapNs, long lastUploadNs, boolean framePending) {
        if (framePending) return true;
        if (lastSwapNs != 0L && (nowNs - lastSwapNs) < ACTIVE_SWAP_WINDOW_NS) return true;
        return lastUploadNs != 0L && (nowNs - lastUploadNs) < IDLE_SLICE_INTERVAL_NS;
    }

    void enqueue(Runnable r) {
        if (r != null) queue.add(r);
    }

    boolean isEmpty() {
        return queue.isEmpty();
    }

    int size() {
        return queue.size();
    }

    /**
     * Drains pending upload tasks within {@code budgetNanos} and {@code maxCount}.
     * Always runs at least one task when non-empty so a single slow upload never starves.
     *
     * @return {@code true} if more tasks remain queued and another drain should be scheduled.
     */
    boolean drainBudget(long budgetNanos, int maxCount, LongSupplier clockNanos, Consumer<RuntimeException> onError) {
        int cap = Math.max(1, maxCount);
        long start = clockNanos.getAsLong();
        int ran = 0;
        while (ran < cap) {
            if (ran > 0 && (clockNanos.getAsLong() - start) >= budgetNanos) break;
            Runnable r = queue.poll();
            if (r == null) return false;
            runOne(r, onError);
            ran++;
        }
        return !queue.isEmpty();
    }

    /** Drains every currently queued upload task without a time or count cap (used by {@code glSync}). */
    void drainAll(Consumer<RuntimeException> onError) {
        for (Runnable r; (r = queue.poll()) != null; ) {
            runOne(r, onError);
        }
    }

    private static void runOne(Runnable r, Consumer<RuntimeException> onError) {
        try {
            r.run();
        } catch (RuntimeException e) {
            if (onError != null) onError.accept(e);
        }
    }
}
