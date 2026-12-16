package dev.invar;

import java.util.ArrayDeque;
import java.util.Objects;
import java.util.function.BooleanSupplier;

/**
 * Pure-Java single-lock bounded FIFO worker queue for Android external URL / Custom Tab launching (no Android imports
 * so {@code UrlLaunchQueueTest} runs on any JVM).
 *
 * Keeps {@code PackageManager.queryIntentActivities}, {@code resolveActivity}, and
 * {@code DomainVerificationManager.getDomainVerificationUserState} Binder IPCs off both {@code invar-logic} and the
 * Android main Looper.
 */
final class UrlLaunchQueue {
    static final int DEFAULT_MAX_PENDING = 64;

    interface Ops {
        /**
         * Resolves and schedules a launch on the background worker thread. Must not block on UI locks; if resolution
         * finds no handler, invokes {@link #onFailure(Runnable)} or returns {@code false}.
         */
        boolean launch(boolean customTab, String url, Runnable onFailed, BooleanSupplier stillWanted);

        /**
         * Optional variant carrying a Custom Tab launch callback ({@code onCustomTabLaunched} invoked only when a
         * Custom Tab was started on the host activity's task).
         */
        default boolean launch(
                boolean customTab,
                String url,
                Runnable onFailed,
                BooleanSupplier stillWanted,
                Runnable onCustomTabLaunched) {
            return launch(customTab, url, onFailed, stillWanted);
        }

        /** Delivers {@code onFailed} (when non-null) on the caller's main thread. */
        void onFailure(Runnable onFailed);

        /** Logs an unexpected worker error without exposing sensitive URL details beyond message. */
        void logError(String msg, Throwable error);
    }

    interface ThreadStarter {
        void start(Thread t);
    }

    private static final class Task {
        final boolean customTab;
        final String url;
        final Runnable onFailed;
        final BooleanSupplier stillWanted;
        final Runnable onCustomTabLaunched;

        Task(
                boolean customTab,
                String url,
                Runnable onFailed,
                BooleanSupplier stillWanted,
                Runnable onCustomTabLaunched) {
            this.customTab = customTab;
            this.url = url;
            this.onFailed = onFailed;
            this.stillWanted = stillWanted;
            this.onCustomTabLaunched = onCustomTabLaunched;
        }
    }

    private final Ops ops;
    private final int maxPending;
    private final boolean autoStart;
    private final ThreadStarter starter;
    private final Object lock = new Object();
    private final ArrayDeque<Task> pending = new ArrayDeque<>();
    private Thread worker;
    private boolean busy;
    private boolean closed;

    UrlLaunchQueue(Ops ops) {
        this(ops, DEFAULT_MAX_PENDING, true, Thread::start);
    }

    UrlLaunchQueue(Ops ops, int maxPending, boolean autoStart) {
        this(ops, maxPending, autoStart, Thread::start);
    }

    UrlLaunchQueue(Ops ops, int maxPending, boolean autoStart, ThreadStarter starter) {
        this.ops = Objects.requireNonNull(ops, "ops");
        this.maxPending = Math.max(1, maxPending);
        this.autoStart = autoStart;
        this.starter = Objects.requireNonNull(starter, "starter");
    }

    /** Enqueues a URL or Custom Tab launch; returns false when invalid, closed, full, or worker start fails. */
    boolean enqueue(boolean customTab, String url, Runnable onFailed) {
        return enqueue(customTab, url, onFailed, null);
    }

    /** Enqueues a URL or Custom Tab launch with an optional cancellation gate. */
    boolean enqueue(boolean customTab, String url, Runnable onFailed, BooleanSupplier stillWanted) {
        return enqueue(customTab, url, onFailed, stillWanted, null);
    }

    /** Enqueues a URL or Custom Tab launch with optional cancellation and Custom Tab launch callback. */
    boolean enqueue(
            boolean customTab,
            String url,
            Runnable onFailed,
            BooleanSupplier stillWanted,
            Runnable onCustomTabLaunched) {
        if (url == null || url.isEmpty()) return false;
        synchronized (lock) {
            if (closed || pending.size() >= maxPending) return false;
            pending.addLast(new Task(customTab, url, onFailed, stillWanted, onCustomTabLaunched));
            if (autoStart && worker == null) {
                Thread t = new Thread(this::workerLoop, "invar-url-launch");
                t.setDaemon(true);
                try {
                    starter.start(t);
                    worker = t;
                } catch (Throwable err) {
                    pending.pollLast();
                    logErrorSafely("url-launch worker start failed", err);
                    return false;
                }
            }
            lock.notifyAll();
            return true;
        }
    }

    /** Runs one queued task synchronously on the current thread (for deterministic JVM tests). */
    boolean drainOne() {
        Task task;
        synchronized (lock) {
            task = pending.pollFirst();
            if (task == null) return false;
            busy = true;
        }
        try {
            runTask(task);
        } finally {
            synchronized (lock) {
                busy = false;
                lock.notifyAll();
            }
        }
        return true;
    }

    /** Waits until all currently queued and in-flight tasks finish (returns false on timeout/interrupt). */
    boolean awaitIdle(long timeoutMs) {
        long clampedMs = Math.max(0L, timeoutMs);
        long waitNs = clampedMs >= (Long.MAX_VALUE / 2L) / 1_000_000L
                ? Long.MAX_VALUE / 2L
                : clampedMs * 1_000_000L;
        long deadline = System.nanoTime() + waitNs;
        synchronized (lock) {
            while (!pending.isEmpty() || busy) {
                long remNs = deadline - System.nanoTime();
                if (remNs <= 0L) return false;
                long ms = remNs / 1_000_000L;
                int ns = (int) (remNs % 1_000_000L);
                try {
                    lock.wait(ms, ns);
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                    return false;
                }
            }
            return true;
        }
    }

    /** Stops accepting new tasks and wakes the worker to exit after pending tasks finish. */
    void shutdown() {
        synchronized (lock) {
            closed = true;
            lock.notifyAll();
        }
    }

    int pendingCount() {
        synchronized (lock) {
            return pending.size();
        }
    }

    boolean hasWorker() {
        synchronized (lock) {
            return worker != null;
        }
    }

    private void workerLoop() {
        for (;;) {
            Task task;
            synchronized (lock) {
                while (pending.isEmpty() && !closed) {
                    try {
                        lock.wait();
                    } catch (InterruptedException e) {
                        if (closed) return;
                    }
                }
                task = pending.pollFirst();
                if (task == null) {
                    if (closed) return;
                    continue;
                }
                busy = true;
            }
            try {
                runTask(task);
            } finally {
                synchronized (lock) {
                    busy = false;
                    lock.notifyAll();
                }
            }
        }
    }

    private void runTask(Task task) {
        if (task.stillWanted != null) {
            try {
                if (!task.stillWanted.getAsBoolean()) return;
            } catch (Throwable t) {
                logErrorSafely("url-launch gate failed", t);
                return;
            }
        }
        boolean ok = false;
        try {
            ok = ops.launch(
                    task.customTab,
                    task.url,
                    task.onFailed,
                    task.stillWanted,
                    task.onCustomTabLaunched);
        } catch (Throwable t) {
            logErrorSafely("url-launch worker failed", t);
        }
        if (!ok && task.onFailed != null) {
            if (task.stillWanted != null) {
                try {
                    if (!task.stillWanted.getAsBoolean()) return;
                } catch (Throwable t) {
                    logErrorSafely("url-launch gate failed", t);
                    return;
                }
            }
            try {
                ops.onFailure(task.onFailed);
            } catch (Throwable t) {
                logErrorSafely("url-launch failure callback failed", t);
            }
        }
    }

    private void logErrorSafely(String msg, Throwable error) {
        try {
            ops.logError(msg, error);
        } catch (Throwable ignored) {
        }
    }
}
