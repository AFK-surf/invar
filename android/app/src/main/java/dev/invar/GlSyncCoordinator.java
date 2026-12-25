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

        /**
         * Waits for the end: at most {@code timeoutMs} for the GL thread to begin, then as long as it takes.
         * {@code stillWaiting} runs on this thread, outside the lock, each time {@link #noticeMs} is reached; it
         * changes neither limit. The two waits are methods of their own so that a system trace of the thread shows
         * which one it is in.
         */
        boolean await(long timeoutMs, LongSupplier nanoClock, Runnable stillWaiting) {
            long start = nanoClock.getAsLong();
            long until = start + timeoutMs * 1_000_000L;
            for (int said = 0; ; said++) {
                long notice = stillWaiting == null ? Long.MAX_VALUE : noticeMs(said) * 1_000_000L;
                if (waitForGlToBegin(start, until, notice, nanoClock)
                        && waitForGlToFinish(start, notice, nanoClock)) {
                    synchronized (this) {
                        return finished;
                    }
                }
                stillWaiting.run();
            }
        }

        boolean await(long timeoutMs, LongSupplier nanoClock) {
            return await(timeoutMs, nanoClock, null);
        }

        /** Whether it is over with (begun, finished or aborted); false: {@code notice} ns passed since {@code start}. */
        private synchronized boolean waitForGlToBegin(long start, long until, long notice, LongSupplier nanoClock) {
            while (!finished && !aborted && state == PENDING) {
                long now = nanoClock.getAsLong();
                long left = (until - now) / 1_000_000L;
                if (left <= 0L) {
                    aborted = true;
                    return true;
                }
                if (now - start >= notice) return false;
                if (!sleep(Math.min(left, millisUp(notice - (now - start))))) return true;
            }
            return true;
        }

        /** As {@link #waitForGlToBegin}, for its end. */
        private synchronized boolean waitForGlToFinish(long start, long notice, LongSupplier nanoClock) {
            while (!finished && !aborted) {
                long passed = notice == Long.MAX_VALUE ? 0L : nanoClock.getAsLong() - start;
                if (passed >= notice) return false;
                if (!sleep(notice == Long.MAX_VALUE ? 0L : millisUp(notice - passed))) return true;
            }
            return true;
        }

        private static long millisUp(long ns) {
            return ns / 1_000_000L + 1L;
        }

        /** Waits under the lock ({@code 0}: until told); false where the thread was interrupted, which gives it up. */
        private boolean sleep(long ms) {
            try {
                wait(ms);
                return true;
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
                if (!finished) aborted = true;
                return false;
            }
        }

        synchronized boolean wasStarted() {
            return state == RUNNING;
        }
    }

    /** When a wait is said to go on: 1 s, 4 s (before the system calls the app not responding), 16 s, 64 s and so on. */
    static long noticeMs(int said) {
        return 1_000L << Math.min(2 * said, 32);
    }

    private final Runnable stillWaiting;

    GlSyncCoordinator() {
        this(null);
    }

    /** {@code stillWaiting}: run on the waiting thread as a wait goes on ({@link #noticeMs}), for diagnostics. */
    GlSyncCoordinator(Runnable stillWaiting) {
        this.stillWaiting = stillWaiting;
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
            return slot.await(timeoutMs, nanoClock, stillWaiting) ? COMPLETED : ABORTED_OR_TIMED_OUT;
        } finally {
            synchronized (this) {
                active.remove(slot);
            }
        }
    }
}
