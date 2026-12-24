package dev.invar;

import java.util.ArrayList;
import java.util.function.LongSupplier;

/**
 * Coordinates synchronous logic-thread -> GL-thread requests without holding the waiter monitor
 * across GL work. Each call gets its own {@link Slot}:
 * <ul>
 *   <li>{@code aliveCheck} is evaluated inside the same lock that registers the waiter, so
 *       {@link #abortAll()} cannot slip between the check and registration.
 *   <li>The timeout applies only while the task has not started yet; once GL work begins, only an
 *       explicit {@link #abortAll()} ({@code onPause} / {@code surfaceDestroyed}) wakes the waiter
 *       early so slow cold shader compilations still succeed when the app stays foregrounded.
 *   <li>{@link Slot#tryFinish()} linearizes completion against abort: if abort won, the GL thread
 *       invokes {@code onUndo} while its context is still current so created objects do not leak.
 *   <li>Unstarted slots are tracked separately so {@link #discardUnstarted()} can release jobs
 *       dropped when {@code GLSurfaceView}'s GL thread exits.
 * </ul>
 * Pure JDK (no Android imports) so {@code FrameMailTest} runs it deterministically.
 */
final class GlSyncCoordinator {
    static final int NOT_ENQUEUED = 0;
    static final int COMPLETED = 1;
    static final int ABORTED_OR_TIMED_OUT = 2;

    interface AliveCheck {
        boolean isAlive();
    }

    interface Enqueuer {
        boolean enqueue(Runnable task);
    }

    interface GlWork {
        boolean run();
    }

    static final class Slot {
        private static final int PENDING = 0;
        private static final int RUNNING = 1;
        private static final int SKIPPED = 2;

        private int state = PENDING;
        private boolean finished;
        private boolean aborted;
        final Runnable onSkip;

        Slot(Runnable onSkip) {
            this.onSkip = onSkip;
        }

        synchronized boolean tryBegin() {
            if (aborted || state != PENDING) return false;
            state = RUNNING;
            notifyAll();
            return true;
        }

        synchronized boolean trySkip() {
            if (state != PENDING) return false;
            state = SKIPPED;
            aborted = true;
            notifyAll();
            return true;
        }

        /** Linearizes completion against abort: returns {@code true} iff waiter will observe COMPLETED. */
        synchronized boolean tryFinish() {
            if (aborted) return false;
            finished = true;
            notifyAll();
            return true;
        }

        synchronized void abort() {
            if (finished) return;
            aborted = true;
            notifyAll();
        }

        synchronized boolean await(long timeoutMs, LongSupplier nanoClock) {
            long until = nanoClock.getAsLong() + timeoutMs * 1_000_000L;
            while (!finished && !aborted) {
                if (state == PENDING) {
                    long left = (until - nanoClock.getAsLong()) / 1_000_000L;
                    if (left <= 0L) {
                        aborted = true;
                        return false;
                    }
                    try {
                        wait(left);
                    } catch (InterruptedException e) {
                        Thread.currentThread().interrupt();
                        if (finished) return true;
                        aborted = true;
                        return false;
                    }
                } else {
                    try {
                        wait();
                    } catch (InterruptedException e) {
                        Thread.currentThread().interrupt();
                        if (finished) return true;
                        aborted = true;
                        return false;
                    }
                }
            }
            return finished;
        }

        synchronized boolean wasStarted() {
            return state == RUNNING;
        }
    }

    private final ArrayList<Slot> active = new ArrayList<>();
    private final ArrayList<Slot> unstarted = new ArrayList<>();

    void abortAll() {
        final Slot[] snapshot;
        synchronized (this) {
            if (active.isEmpty()) return;
            snapshot = active.toArray(new Slot[0]);
        }
        for (Slot s : snapshot) {
            s.abort();
        }
    }

    /** Releases any queued unstarted jobs dropped when the GL thread exited. */
    void discardUnstarted() {
        final Slot[] snapshot;
        synchronized (this) {
            if (unstarted.isEmpty()) return;
            snapshot = unstarted.toArray(new Slot[0]);
            unstarted.clear();
        }
        for (Slot s : snapshot) {
            if (s.trySkip() && s.onSkip != null) {
                s.onSkip.run();
            }
        }
    }

    int submit(AliveCheck aliveCheck, long timeoutMs, Enqueuer enqueuer, GlWork work,
               Runnable onSkip, Runnable onUndo, Runnable onCommit, Runnable afterRun) {
        return submit(aliveCheck, timeoutMs, System::nanoTime, enqueuer, work, onSkip, onUndo, onCommit, afterRun);
    }

    int submit(AliveCheck aliveCheck, long timeoutMs, LongSupplier nanoClock, Enqueuer enqueuer,
               GlWork work, Runnable onSkip, Runnable onUndo, Runnable onCommit, Runnable afterRun) {
        final Slot slot = new Slot(onSkip);
        synchronized (this) {
            if (!aliveCheck.isAlive()) return NOT_ENQUEUED;
            active.add(slot);
            unstarted.add(slot);
        }
        boolean queued = false;
        try {
            queued = enqueuer.enqueue(() -> {
                boolean begin = slot.tryBegin();
                synchronized (this) {
                    unstarted.remove(slot);
                }
                if (!begin) {
                    if (slot.trySkip() && slot.onSkip != null) {
                        slot.onSkip.run();
                    }
                    return;
                }
                boolean ranOk = false;
                try {
                    ranOk = work.run();
                } finally {
                    boolean committed = slot.tryFinish();
                    if (committed) {
                        if (onCommit != null) onCommit.run();
                    } else {
                        if (onUndo != null) onUndo.run();
                    }
                }
                if (ranOk && afterRun != null) afterRun.run();
            });
        } catch (RuntimeException e) {
            queued = false;
        }
        if (!queued) {
            synchronized (this) {
                active.remove(slot);
                unstarted.remove(slot);
            }
            return NOT_ENQUEUED;
        }
        try {
            return slot.await(timeoutMs, nanoClock) ? COMPLETED : ABORTED_OR_TIMED_OUT;
        } finally {
            synchronized (this) {
                active.remove(slot);
            }
        }
    }
}
