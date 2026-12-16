package dev.invar;

import java.util.function.IntPredicate;

/**
 * Pure-Java thread-safe 4-state generation state machine tracking in-app Custom Tab launches
 * ({@code open_tab} / {@code close_tab}):
 * <ul>
 *   <li>{@link State#IDLE}: no active Custom Tab tracked.</li>
 *   <li>{@link State#PENDING}: launch is queued on the URL worker or main Looper.</li>
 *   <li>{@link State#LAUNCHING}: {@code startActivity} succeeded while {@code MainActivity} was still resumed
 *       ({@code onPause()} has not fired yet); a {@code close_tab()} arriving here is deferred until {@code onPause()}.</li>
 *   <li>{@link State#PAUSED}: {@code MainActivity.onPause()} ran with the Custom Tab on top; {@code close_tab()}
 *       brings {@code MainActivity} back to front once.</li>
 * </ul>
 */
final class OpenTabState {
    enum State {
        IDLE,
        PENDING,
        LAUNCHING,
        PAUSED
    }

    private int gen;
    private int activeGen;
    private int pendingFrontGen;
    private State state = State.IDLE;
    private boolean closePending;

    /**
     * Atomically reserves the next generation and invokes {@code enqueueAction} under this monitor.
     * State transitions to {@link State#PENDING} only if {@code enqueueAction} returns {@code true},
     * exposing zero intermediate state on enqueue failure (lock order is strictly {@code OpenTabState -> UrlLaunchQueue}).
     */
    synchronized boolean tryOpen(IntPredicate enqueueAction) {
        int next = gen + 1;
        if (next == 0) next = 1;
        if (!enqueueAction.test(next)) {
            return false;
        }
        gen = next;
        activeGen = next;
        pendingFrontGen = 0;
        state = State.PENDING;
        closePending = false;
        return true;
    }

    /** Synchronously snapshots the active tab generation (or {@code 0} when idle) before posting to {@code Host.main}. */
    synchronized int snapshotActiveGen() {
        return state == State.IDLE ? 0 : activeGen;
    }

    synchronized boolean isStillWanted(int g) {
        return state == State.PENDING && activeGen == g && !closePending;
    }

    /**
     * Marks Custom Tab {@code startActivity} as succeeded for generation {@code g}.
     * Returns {@code true} if a deferred close must bring {@code MainActivity} forward immediately
     * (activity is already paused and {@code closePending} was set).
     */
    synchronized boolean markCustomTabLaunched(int g, boolean isResumed) {
        if (state != State.PENDING || activeGen != g) return false;
        if (closePending) {
            if (!isResumed) {
                state = State.IDLE;
                activeGen = 0;
                closePending = false;
                pendingFrontGen = g;
                return true;
            }
            state = State.LAUNCHING;
            return false;
        }
        state = isResumed ? State.LAUNCHING : State.PAUSED;
        return false;
    }

    /**
     * Marks a queued launch as failed ({@code onFailed}).
     * Returns {@code true} iff {@code g} was still the active pending generation.
     */
    synchronized boolean markLaunchEnded(int g) {
        if (state == State.PENDING && activeGen == g) {
            state = State.IDLE;
            activeGen = 0;
            closePending = false;
            return true;
        }
        return false;
    }

    /**
     * Called from {@code MainActivity.onPause()}. Transitions {@code LAUNCHING -> PAUSED}, or if a close
     * was deferred while launching, resets to {@code IDLE} and returns the generation to bring forward once.
     */
    synchronized int onActivityPause() {
        if (state != State.LAUNCHING) return 0;
        if (closePending) {
            int g = activeGen;
            state = State.IDLE;
            activeGen = 0;
            closePending = false;
            pendingFrontGen = g;
            return g;
        }
        state = State.PAUSED;
        return 0;
    }

    /**
     * Called from {@code MainActivity.onResume()}. Clears {@code LAUNCHING}/{@code PAUSED} and any stale
     * pending front request, while preserving a newly queued {@code PENDING} open.
     */
    synchronized void onActivityResume() {
        pendingFrontGen = 0;
        if (state == State.PAUSED || state == State.LAUNCHING) {
            state = State.IDLE;
            activeGen = 0;
            closePending = false;
        }
    }

    /**
     * Invalidates all tracked state and pending front requests (e.g. when another auth flow takes over).
     */
    synchronized void invalidate() {
        gen++;
        if (gen == 0) gen = 1;
        state = State.IDLE;
        activeGen = 0;
        pendingFrontGen = 0;
        closePending = false;
    }

    /**
     * Requests closing the tracked Custom Tab matching {@code expectedGen}.
     * If {@code expectedGen == 0} or {@code activeGen != expectedGen}, returns {@code 0} without mutating state.
     */
    synchronized int requestClose(int expectedGen, boolean isResumed) {
        if (expectedGen == 0 || activeGen != expectedGen) return 0;
        switch (state) {
            case IDLE:
                return 0;
            case PENDING:
                state = State.IDLE;
                activeGen = 0;
                closePending = false;
                return 0;
            case LAUNCHING:
                closePending = true;
                if (!isResumed) {
                    int g = activeGen;
                    state = State.IDLE;
                    activeGen = 0;
                    closePending = false;
                    pendingFrontGen = g;
                    return g;
                }
                return 0;
            case PAUSED:
                if (!isResumed) {
                    int g = activeGen;
                    state = State.IDLE;
                    activeGen = 0;
                    closePending = false;
                    pendingFrontGen = g;
                    return g;
                }
                state = State.IDLE;
                activeGen = 0;
                closePending = false;
                return 0;
            default:
                return 0;
        }
    }

    /**
     * Final main-thread guard before calling {@code startActivity(MainActivity)}.
     * Returns {@code true} only if {@code g} is still the active pending front request and the activity is not resumed.
     */
    synchronized boolean consumeFrontRequest(int g, boolean isResumed) {
        if (g == 0 || pendingFrontGen != g) return false;
        pendingFrontGen = 0;
        return !isResumed;
    }
}
