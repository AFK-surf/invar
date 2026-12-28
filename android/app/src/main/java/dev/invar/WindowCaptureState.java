package dev.invar;

import java.util.function.Supplier;

/**
 * Tracks and applies the primary window's capture-exclusion flag ({@code FLAG_SECURE}) across
 * UI/non-UI callers and Activity recreation. Uses tri-state {@code desired} ({@code null} when
 * never set, {@link Boolean#TRUE}, or {@link Boolean#FALSE}) so Activity lifecycle sync never
 * clears a {@code FLAG_SECURE} configured externally before this API is called.
 *
 * <p>Off-UI enable calls wait with a bounded timeout ({@link #DEFAULT_SYNC_TIMEOUT_NS}) until the
 * UI thread writes {@code FLAG_SECURE} to the live Android {@code Window} parameters, eliminating
 * unbounded main-Looper queue lag. System compositor enforcement ({@code ViewRootImpl}
 * {@code relayoutAsync} to SurfaceFlinger) still takes roughly 1–3 frames after
 * {@code Window.addFlags(FLAG_SECURE)} returns, so this barrier guarantees UI-thread parameter
 * publication rather than zero-frame compositor isolation. If a three-thread cycle occurs during
 * cold start or continuous resize (render -> UI -> logic), the bounded 150 ms timeout fails closed
 * by returning {@code false} instead of deadlocking, and already-protected live targets take a
 * zero-blocking idempotent fast path.
 *
 * <p>No {@code android.*} imports here so {@code android/host/WindowCaptureStateTest.java} runs on
 * a plain JDK.
 */
final class WindowCaptureState {
    interface WindowTarget {
        boolean isAlive();
        boolean setSecure(boolean exclude);

        /**
         * Stable identity of the underlying window/Activity so wrapper objects created per call
         * can still participate in the idempotent fast path without falsely matching a recreated
         * or different Activity window.
         */
        default Object identity() {
            return this;
        }
    }

    interface UiDispatcher {
        boolean isUiThread();
        boolean post(Runnable action);
    }

    static final long DEFAULT_SYNC_TIMEOUT_NS = 150_000_000L;

    private final Object lock = new Object();
    private final long syncTimeoutNs;
    private Boolean desired;
    private boolean pendingApply;
    private long desiredGen;
    private long appliedGen;
    private Boolean appliedValue;
    private Object appliedTargetIdentity;
    private long completedGen;

    WindowCaptureState() {
        this(DEFAULT_SYNC_TIMEOUT_NS);
    }

    WindowCaptureState(long syncTimeoutNs) {
        if (syncTimeoutNs <= 0L) {
            throw new IllegalArgumentException("syncTimeoutNs must be positive");
        }
        this.syncTimeoutNs = syncTimeoutNs;
    }

    /** {@code null} if never set via this API, otherwise the latest accepted exclusion state. */
    Boolean desired() {
        synchronized (lock) {
            return desired;
        }
    }

    /**
     * Updates capture exclusion for window {@code wid}. Only primary window {@code 0} is supported.
     *
     * <p>On the UI thread, applies {@code FLAG_SECURE} synchronously and returns whether
     * {@link WindowTarget#setSecure(boolean)} succeeded.
     *
     * <p>Off the UI thread:
     * <ul>
     *   <li>When {@code exclude == true} and the same live target is already protected with no
     *       pending update, returns {@code true} immediately without posting or blocking.</li>
     *   <li>Otherwise enqueues a coalesced UI-thread update before publishing {@code desired}, so a
     *       failed dispatch leaves state untouched and returns {@code false}.</li>
     *   <li>For {@code exclude == true}, waits up to {@code syncTimeoutNs} (default 150 ms) until
     *       the UI thread finishes applying {@code FLAG_SECURE} to a live target. Fails closed
     *       ({@code false}) on timeout, thread interruption (restoring the interrupt flag), dead
     *       target, concurrent override to {@code false}, or {@code setSecure} returning
     *       {@code false}/throwing. On timeout, {@code desired} remains {@code true} and the queued
     *       UI task will still apply {@code FLAG_SECURE} once drained unless a subsequent
     *       {@code exclude == false} call clears it.</li>
     *   <li>For {@code exclude == false}, returns {@code true} once enqueued without waiting.</li>
     * </ul>
     *
     * <p>Returns {@code false} for invalid {@code wid} or when no live target is available.
     */
    boolean setExcludeFromCapture(int wid, boolean exclude, WindowTarget target, UiDispatcher ui,
            Supplier<WindowTarget> currentTarget) {
        if (wid != 0 || target == null || !target.isAlive() || ui == null) {
            return false;
        }
        if (ui.isUiThread()) {
            long gen;
            synchronized (lock) {
                desired = exclude;
                pendingApply = false;
                gen = ++desiredGen;
            }
            boolean applied = false;
            try {
                applied = target.setSecure(exclude);
            } finally {
                recordCompletion(gen, exclude, applied, applied ? target.identity() : null);
            }
            return applied;
        }
        long myGen;
        synchronized (lock) {
            if (exclude && !pendingApply
                    && Boolean.TRUE.equals(desired)
                    && Boolean.TRUE.equals(appliedValue)
                    && appliedGen > 0L
                    && appliedGen == desiredGen
                    && appliedTargetIdentity != null
                    && appliedTargetIdentity == target.identity()) {
                return true;
            }
            if (!pendingApply) {
                if (!ui.post(() -> applyPending(currentTarget))) {
                    return false;
                }
                pendingApply = true;
            }
            desired = exclude;
            myGen = ++desiredGen;
            if (!exclude) {
                return true;
            }
        }
        return awaitSecureApplied(myGen);
    }

    private boolean awaitSecureApplied(long targetGen) {
        long deadlineNs = System.nanoTime() + syncTimeoutNs;
        synchronized (lock) {
            while (true) {
                if (appliedGen >= targetGen) {
                    return Boolean.TRUE.equals(appliedValue);
                }
                if (completedGen >= targetGen) {
                    return false;
                }
                long remainingNs = deadlineNs - System.nanoTime();
                if (remainingNs <= 0L) {
                    return false;
                }
                long waitMs = remainingNs / 1_000_000L;
                int waitNs = (int) (remainingNs % 1_000_000L);
                try {
                    lock.wait(waitMs, waitNs);
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                    return false;
                }
            }
        }
    }

    private void applyPending(Supplier<WindowTarget> currentTarget) {
        Boolean want;
        long gen;
        synchronized (lock) {
            pendingApply = false;
            want = desired;
            gen = desiredGen;
        }
        boolean applied = false;
        Object targetId = null;
        try {
            if (want != null) {
                WindowTarget t = currentTarget != null ? currentTarget.get() : null;
                if (t != null && t.isAlive()) {
                    applied = t.setSecure(want);
                    if (applied) {
                        targetId = t.identity();
                    }
                }
            }
        } finally {
            recordCompletion(gen, want, applied, targetId);
        }
    }

    /**
     * Applies the current exclusion state to a newly created or resumed Activity window on the UI
     * thread. No-op when {@link #setExcludeFromCapture} has never succeeded ({@code desired == null}).
     */
    void syncToTarget(WindowTarget target) {
        if (target == null || !target.isAlive()) return;
        Boolean want;
        long gen;
        synchronized (lock) {
            want = desired;
            if (want == null) return;
            gen = desiredGen;
            pendingApply = false;
        }
        boolean applied = false;
        try {
            applied = target.setSecure(want);
        } finally {
            recordCompletion(gen, want, applied, applied ? target.identity() : null);
        }
    }

    private void recordCompletion(long gen, Boolean value, boolean applied, Object targetId) {
        synchronized (lock) {
            if (gen > completedGen) {
                completedGen = gen;
            }
            if (applied && gen >= appliedGen) {
                appliedGen = gen;
                appliedValue = value;
                appliedTargetIdentity = targetId;
            } else if (!applied && gen >= appliedGen) {
                appliedTargetIdentity = null;
            }
            lock.notifyAll();
        }
    }
}
