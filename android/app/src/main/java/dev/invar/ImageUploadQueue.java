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
    private final ConcurrentLinkedQueue<Runnable> queue = new ConcurrentLinkedQueue<>();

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
