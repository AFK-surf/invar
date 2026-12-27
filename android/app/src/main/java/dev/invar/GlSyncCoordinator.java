package dev.invar;

import java.util.ArrayList;
import java.util.function.LongSupplier;

/**
 * Coordinates synchronous logic-thread -> GL-thread requests without holding the waiter monitor
 * across GL work. Each call gets its own {@link Slot}:
 * <ul>
 *   <li>{@code aliveCheck} is evaluated inside the same lock that registers the waiter, so
 *       {@link #abortAll()} cannot slip between the check and registration.
 *   <li>The limit ({@link #BEGIN_MS}) applies only while the task has not started yet; once GL work begins, only an
 *       explicit {@link #abortAll()} ({@code onPause} / {@code surfaceDestroyed}) wakes the waiter
 *       early so slow cold shader compilations still succeed when the app stays foregrounded.
 *   <li>{@link Slot#tryFinish()} linearizes completion against abort: if abort won, the GL thread
 *       invokes {@code onUndo} while its context is still current so created objects do not leak.
 *   <li>Unstarted slots are tracked separately so {@link #discardUnstarted()} can release jobs
 *       dropped when {@code GLSurfaceView}'s GL thread exits, and {@link #runUnstarted()} can do them
 *       before the GL thread takes its queue.
 * </ul>
 * Pure JDK (no Android imports) so {@code FrameMailTest} runs it deterministically.
 */
final class GlSyncCoordinator {
    // What submit answers (android_host.c gl_sync). NOT_ENQUEUED alone says that no callback ran or will.
    static final int NOT_ENQUEUED = 0;
    static final int COMPLETED = 1;
    static final int ABORTED = 2;
    static final int TIMED_OUT = 3;

    /**
     * How long a call waits for the GL thread to begin it. The GL thread takes what is queued between two frames, so a
     * call waits for the end of the one being drawn: seconds, where it is the first to use many shaders or draws much
     * 3D. Nothing else can be shown meanwhile and the caller has no other way to what it asked, so giving up then only
     * loses it. This is no measure of a slow GL thread, then, but the end of a stuck one (a driver that hangs).
     */
    static final long BEGIN_MS = 30_000L;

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
        private boolean timedOut;
        final Runnable onSkip;
        /** What is queued for it: does it, or lets it go, the first time it is run. Set before it is registered. */
        Runnable task;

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
                    aborted = timedOut = true;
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

        synchronized boolean timedOut() {
            return timedOut;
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

    /**
     * (GL thread, between two frames) Everything asked and not begun, done now in its order: for a GL thread that is
     * about to wait for the app's thread, which may be waiting here ({@link FrameMail#awaitFresh}). What the GL
     * thread's own queue holds for each finds it begun, and does nothing. {@code before} does what else was asked of
     * the GL thread: run once the next is known, so nothing asked before that one is left for after it.
     */
    void runUnstarted(Runnable before) {
        while (true) {
            final Slot next;
            synchronized (this) {
                if (unstarted.isEmpty()) return;
                next = unstarted.get(0);
            }
            before.run();
            next.task.run();
        }
    }

    int submit(AliveCheck aliveCheck, long timeoutMs, Enqueuer enqueuer, GlWork work,
               Runnable onSkip, Runnable onUndo, Runnable onCommit, Runnable afterRun) {
        return submit(aliveCheck, timeoutMs, System::nanoTime, enqueuer, work, onSkip, onUndo, onCommit, afterRun);
    }

    int submit(AliveCheck aliveCheck, long timeoutMs, LongSupplier nanoClock, Enqueuer enqueuer,
               GlWork work, Runnable onSkip, Runnable onUndo, Runnable onCommit, Runnable afterRun) {
        final Slot slot = new Slot(onSkip);
        slot.task = () -> {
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
        };
        synchronized (this) {
            if (!aliveCheck.isAlive()) return NOT_ENQUEUED;
            active.add(slot);
            unstarted.add(slot);
        }
        boolean queued = false;
        try {
            queued = enqueuer.enqueue(slot.task);
        } catch (RuntimeException | Error e) {
            // (one that could not take it, out of memory for one, is one that did not)
        }
        // Not queued, and no thread took it up or let it go meanwhile: from here on nobody will, so its caller may free
        // what it is made of. Else it is waited for as any.
        if (!queued && slot.trySkip()) {
            synchronized (this) {
                active.remove(slot);
                unstarted.remove(slot);
            }
            return NOT_ENQUEUED;
        }
        try {
            if (slot.await(timeoutMs, nanoClock, stillWaiting)) return COMPLETED;
            return slot.timedOut() ? TIMED_OUT : ABORTED;
        } finally {
            synchronized (this) {
                active.remove(slot);
            }
        }
    }
}
