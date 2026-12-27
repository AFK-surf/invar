package dev.invar;

import java.util.function.Supplier;

/**
 * Tracks and applies the primary window's capture-exclusion flag ({@code FLAG_SECURE}) across
 * UI/non-UI callers and Activity recreation. Uses tri-state {@code desired} ({@code null} when
 * never set, {@link Boolean#TRUE}, or {@link Boolean#FALSE}) so Activity lifecycle sync never
 * clears a {@code FLAG_SECURE} configured externally before this API is called.
 * No {@code android.*} imports here so {@code android/host/WindowCaptureStateTest.java} runs on a plain JDK.
 */
final class WindowCaptureState {
    interface WindowTarget {
        boolean isAlive();
        void setSecure(boolean exclude);
    }

    interface UiDispatcher {
        boolean isUiThread();
        boolean post(Runnable action);
    }

    private final Object lock = new Object();
    private Boolean desired;
    private boolean pendingApply;

    /** {@code null} if never set via this API, otherwise the latest accepted exclusion state. */
    Boolean desired() {
        synchronized (lock) {
            return desired;
        }
    }

    /**
     * Updates capture exclusion for window {@code wid}. Only primary window {@code 0} is supported.
     * On the UI thread, applies {@code FLAG_SECURE} synchronously. Off the UI thread, enqueues a
     * coalesced UI-thread update before publishing {@code desired}, so a failed dispatch leaves
     * state untouched and returns {@code false}. Returns {@code false} for invalid {@code wid} or
     * when no live target is available.
     */
    boolean setExcludeFromCapture(int wid, boolean exclude, WindowTarget target, UiDispatcher ui,
            Supplier<WindowTarget> currentTarget) {
        if (wid != 0 || target == null || !target.isAlive() || ui == null) {
            return false;
        }
        if (ui.isUiThread()) {
            synchronized (lock) {
                desired = exclude;
                pendingApply = false;
            }
            target.setSecure(exclude);
            return true;
        }
        synchronized (lock) {
            if (!pendingApply) {
                if (!ui.post(() -> applyPending(currentTarget))) {
                    return false;
                }
                pendingApply = true;
            }
            desired = exclude;
        }
        return true;
    }

    private void applyPending(Supplier<WindowTarget> currentTarget) {
        Boolean want;
        synchronized (lock) {
            pendingApply = false;
            want = desired;
        }
        if (want == null) return;
        WindowTarget t = currentTarget != null ? currentTarget.get() : null;
        if (t != null && t.isAlive()) {
            t.setSecure(want);
        }
    }

    /**
     * Applies the current exclusion state to a newly created or resumed Activity window on the UI
     * thread. No-op when {@link #setExcludeFromCapture} has never succeeded ({@code desired == null}).
     */
    void syncToTarget(WindowTarget target) {
        if (target == null || !target.isAlive()) return;
        Boolean want;
        synchronized (lock) {
            want = desired;
            if (want == null) return;
            pendingApply = false;
        }
        target.setSecure(want);
    }
}
