package dev.invar;

import java.util.ArrayDeque;
import java.util.Queue;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;

/**
 * Pure-JDK tests for {@link WindowCaptureState}: tri-state preservation of external FLAG_SECURE,
 * FLAG_SECURE add/clear, idempotency, invalid wid, missing/dead Activity handling, UI vs non-UI
 * thread dispatch, bounded cross-thread enable barrier (guarantees UI-thread Window parameter write
 * without unbounded queue lag; system compositor enforcement still takes roughly 1-3 frames),
 * idempotent zero-blocking fast path and target-switch isolation, timeout/interrupt/dead-target/
 * setSecure-false/exception fail-closed semantics, rapid toggle coalescing and interleaving, UI
 * override ahead of queued drain, Activity handoff before drain, failed UI post isolation/recovery,
 * and Activity recreation/resume synchronization.
 */
public final class WindowCaptureStateTest {
    private static final long BARRIER_TIMEOUT_NS = TimeUnit.SECONDS.toNanos(60);
    private static int failed;

    private static final class FakeWindow implements WindowCaptureState.WindowTarget {
        volatile boolean alive = true;
        volatile boolean secure;
        volatile boolean allowSetSecure = true;
        final AtomicInteger addCalls = new AtomicInteger();
        final AtomicInteger clearCalls = new AtomicInteger();
        volatile RuntimeException throwOnSet;
        volatile Runnable onSetSecure;
        final Object id;

        FakeWindow() {
            this.id = this;
        }

        FakeWindow(Object sharedIdentity) {
            this.id = sharedIdentity;
        }

        @Override
        public boolean isAlive() {
            return alive;
        }

        @Override
        public boolean setSecure(boolean exclude) {
            Runnable hook = onSetSecure;
            if (hook != null) hook.run();
            RuntimeException ex = throwOnSet;
            if (ex != null) throw ex;
            if (!allowSetSecure) return false;
            if (exclude) {
                addCalls.incrementAndGet();
                secure = true;
            } else {
                clearCalls.incrementAndGet();
                secure = false;
            }
            return true;
        }

        @Override
        public Object identity() {
            return id;
        }
    }

    private static final class FakeUi implements WindowCaptureState.UiDispatcher {
        volatile Thread uiThreadRef = Thread.currentThread();
        volatile boolean allowPost = true;
        final Object qLock = new Object();
        final Queue<Runnable> queue = new ArrayDeque<>();
        int totalPosted;

        @Override
        public boolean isUiThread() {
            return Thread.currentThread() == uiThreadRef;
        }

        @Override
        public boolean post(Runnable action) {
            synchronized (qLock) {
                if (!allowPost) return false;
                queue.add(action);
                totalPosted++;
                qLock.notifyAll();
                return true;
            }
        }

        int queueSize() {
            synchronized (qLock) {
                return queue.size();
            }
        }

        int totalPosted() {
            synchronized (qLock) {
                return totalPosted;
            }
        }

        boolean awaitPostedAtLeast(int wantTotal, long timeoutMs) throws InterruptedException {
            long deadline = System.nanoTime() + TimeUnit.MILLISECONDS.toNanos(timeoutMs);
            synchronized (qLock) {
                while (totalPosted < wantTotal) {
                    long rem = deadline - System.nanoTime();
                    if (rem <= 0L) return false;
                    qLock.wait(rem / 1_000_000L, (int) (rem % 1_000_000L));
                }
                return true;
            }
        }

        int drain() {
            int n = 0;
            while (true) {
                Runnable r;
                synchronized (qLock) {
                    r = queue.poll();
                }
                if (r == null) return n;
                r.run();
                n++;
            }
        }

        boolean drainOne() {
            Runnable r;
            synchronized (qLock) {
                r = queue.poll();
            }
            if (r == null) return false;
            r.run();
            return true;
        }
    }

    private static final class BgCall {
        final Thread thread;
        final CountDownLatch done = new CountDownLatch(1);
        final AtomicBoolean result = new AtomicBoolean();
        final AtomicBoolean interruptedAfter = new AtomicBoolean();
        final AtomicReference<Throwable> error = new AtomicReference<>();

        BgCall(String name, java.util.function.BooleanSupplier action) {
            this.thread = new Thread(() -> {
                try {
                    result.set(action.getAsBoolean());
                    interruptedAfter.set(Thread.currentThread().isInterrupted());
                } catch (Throwable t) {
                    error.set(t);
                } finally {
                    done.countDown();
                }
            }, name);
            this.thread.setDaemon(true);
            this.thread.start();
        }

        boolean awaitTimedWaiting(long timeoutMs) throws InterruptedException {
            long deadline = System.nanoTime() + TimeUnit.MILLISECONDS.toNanos(timeoutMs);
            while (System.nanoTime() < deadline) {
                if (done.getCount() == 0) return false;
                if (thread.getState() == Thread.State.TIMED_WAITING) return true;
                Thread.yield();
            }
            return thread.getState() == Thread.State.TIMED_WAITING;
        }

        boolean awaitDone(long timeoutMs) throws InterruptedException {
            return done.await(timeoutMs, TimeUnit.MILLISECONDS);
        }
    }

    private static void check(boolean ok, String what) {
        if (ok) return;
        failed++;
        StackTraceElement at = new Throwable().getStackTrace()[1];
        System.err.println("WindowCaptureStateTest.java:" + at.getLineNumber() + ": failed: " + what);
    }

    private static void eq(int got, int want, String what) {
        check(got == want, what + ": got " + got + ", want " + want);
    }

    public static void main(String[] args) throws Exception {
        testBasicAndUiThread();
        testCrossThreadEnableBarrierAndFastPath();
        testTimeoutFailClosedAndRetryCoalescing();
        testDefaultConstructorTimeout();
        testInterruptFailClosed();
        testTargetDiesBeforeDrain();
        testRapidToggleCoalescingAndInterleaving();
        testUiOverrideAheadOfQueuedDrain();
        testActivityHandoffAndSyncToTarget();
        testSetSecureExceptionFailClosed();
        testSetSecureReturnsFalseFailClosed();

        if (failed > 0) {
            System.err.println("WindowCaptureStateTest: " + failed + " failed");
            System.exit(1);
        }
        System.out.println("WindowCaptureStateTest: ok");
    }

    private static void testBasicAndUiThread() throws Exception {
        WindowCaptureState s = new WindowCaptureState(BARRIER_TIMEOUT_NS);
        FakeWindow w = new FakeWindow();
        FakeUi ui = new FakeUi();
        FakeWindow[] active = { w };

        // Default state is null (unset); syncToTarget must NOT clear externally configured FLAG_SECURE.
        check(s.desired() == null, "default desired is null");
        FakeWindow externalSecure = new FakeWindow();
        externalSecure.secure = true;
        s.syncToTarget(externalSecure);
        check(externalSecure.secure, "unset syncToTarget preserves external FLAG_SECURE");
        eq(externalSecure.addCalls.get(), 0, "unset syncToTarget does not call addFlags");
        eq(externalSecure.clearCalls.get(), 0, "unset syncToTarget does not call clearFlags");

        // Invalid wid / null target / dead target / null ui return false without mutating state.
        check(!s.setExcludeFromCapture(-1, true, w, ui, () -> active[0]), "negative wid returns false");
        check(!s.setExcludeFromCapture(1, true, w, ui, () -> active[0]), "secondary wid 1 returns false");
        check(!s.setExcludeFromCapture(99, true, w, ui, () -> active[0]), "unknown wid 99 returns false");
        check(!s.setExcludeFromCapture(0, true, null, ui, () -> null), "null target returns false");
        check(!s.setExcludeFromCapture(0, true, w, null, () -> active[0]), "null ui returns false");
        w.alive = false;
        check(!s.setExcludeFromCapture(0, true, w, ui, () -> active[0]), "dead target returns false");
        check(s.desired() == null, "invalid/dead calls leave desired null");
        eq(w.addCalls.get(), 0, "invalid/dead calls do not add flag");
        w.alive = true;

        // First ui.post failure when desired is null leaves state untouched and invisible to syncToTarget,
        // and subsequent dispatch succeeds once posting recovers.
        ui.allowPost = false;
        BgCall failedPost = new BgCall("bg-failed-post",
                () -> s.setExcludeFromCapture(0, true, w, ui, () -> active[0]));
        check(failedPost.awaitDone(2000), "failed ui.post returns promptly");
        check(failedPost.error.get() == null, "failed ui.post throws no error");
        check(!failedPost.result.get(), "initial failed ui.post returns false");
        check(s.desired() == null, "initial failed ui.post keeps desired null");
        s.syncToTarget(externalSecure);
        check(externalSecure.secure && externalSecure.clearCalls.get() == 0 && externalSecure.addCalls.get() == 0,
                "syncToTarget does not observe failed post state");

        ui.allowPost = true;
        int beforePost = ui.totalPosted();
        BgCall recovered = new BgCall("bg-recover-post",
                () -> s.setExcludeFromCapture(0, true, w, ui, () -> active[0]));
        check(ui.awaitPostedAtLeast(beforePost + 1, 2000), "recovery bg post enqueues runnable");
        eq(ui.drain(), 1, "recovery runnable drained");
        check(recovered.awaitDone(2000), "recovery bg enable completes after drain");
        check(recovered.result.get(), "recovery bg enable returns true after UI apply");
        check(Boolean.TRUE.equals(s.desired()) && w.secure, "recovery runnable applies FLAG_SECURE");
        eq(w.addCalls.get(), 1, "recovery enable calls addFlags once");

        // UI thread: repeat enable (idempotent), disable, repeat disable (idempotent) apply synchronously.
        check(s.setExcludeFromCapture(0, true, w, ui, () -> active[0]), "ui repeat enable returns true");
        check(Boolean.TRUE.equals(s.desired()) && w.secure, "ui repeat enable keeps FLAG_SECURE");
        eq(w.addCalls.get(), 2, "ui repeat enable reapplies flag");

        check(s.setExcludeFromCapture(0, false, w, ui, () -> active[0]), "ui thread disable returns true");
        check(Boolean.FALSE.equals(s.desired()) && !w.secure, "ui disable clears FLAG_SECURE");
        eq(w.clearCalls.get(), 1, "ui disable calls clearFlags once");

        check(s.setExcludeFromCapture(0, false, w, ui, () -> active[0]), "ui repeat disable returns true");
        check(Boolean.FALSE.equals(s.desired()) && !w.secure, "ui repeat disable keeps clear");
        eq(w.clearCalls.get(), 2, "ui repeat disable reapplies clear");

        // Failed ui.post after desired is already FALSE preserves FALSE without clobbering.
        ui.allowPost = false;
        BgCall failedAfterFalse = new BgCall("bg-failed-after-false",
                () -> s.setExcludeFromCapture(0, true, w, ui, () -> active[0]));
        check(failedAfterFalse.awaitDone(2000), "failed ui.post after FALSE returns promptly");
        check(!failedAfterFalse.result.get(), "failed ui.post after FALSE returns false");
        check(Boolean.FALSE.equals(s.desired()), "failed ui.post preserves prior FALSE");
    }

    private static void testCrossThreadEnableBarrierAndFastPath() throws Exception {
        WindowCaptureState s = new WindowCaptureState(BARRIER_TIMEOUT_NS);
        Object sharedActivity = new Object();
        FakeWindow w = new FakeWindow(sharedActivity);
        FakeUi ui = new FakeUi();

        // Off-UI enable must wait until the UI thread has actually called setSecure(true).
        BgCall enable = new BgCall("bg-enable-barrier",
                () -> s.setExcludeFromCapture(0, true, w, ui, () -> w));
        check(ui.awaitPostedAtLeast(1, 2000), "bg enable posts runnable");
        check(enable.awaitTimedWaiting(2000), "bg enable blocks on bounded barrier before UI drain");
        check(enable.done.getCount() == 1, "bg enable does not return before UI drain");
        check(!w.secure && w.addCalls.get() == 0, "window is not touched off UI thread");

        eq(ui.drain(), 1, "UI drains enable runnable");
        check(enable.awaitDone(2000), "bg enable wakes immediately after UI drain");
        check(enable.error.get() == null && enable.result.get(), "bg enable returns true once FLAG_SECURE applied");
        check(w.secure && w.addCalls.get() == 1, "FLAG_SECURE is already active when bg enable returns");

        // Idempotent zero-blocking fast path: same live protected target skips ui.post and returns true immediately.
        int postsBeforeFast = ui.totalPosted();
        BgCall fastSame = new BgCall("bg-fast-same",
                () -> s.setExcludeFromCapture(0, true, w, ui, () -> w));
        check(fastSame.awaitDone(2000) && fastSame.result.get(), "idempotent bg enable returns true without UI drain");
        eq(ui.totalPosted(), postsBeforeFast, "idempotent fast path does not post to UI");
        eq(w.addCalls.get(), 1, "idempotent fast path does not re-invoke setSecure");

        // Fresh wrapper with the same underlying identity (mirroring Host.captureTarget(activity)) also hits fast path.
        FakeWindow wWrapper = new FakeWindow(sharedActivity);
        BgCall fastWrapper = new BgCall("bg-fast-wrapper",
                () -> s.setExcludeFromCapture(0, true, wWrapper, ui, () -> wWrapper));
        check(fastWrapper.awaitDone(2000) && fastWrapper.result.get(), "wrapper with same identity hits fast path");
        eq(ui.totalPosted(), postsBeforeFast, "wrapper fast path does not post to UI");

        // Switching to a new Target instance (different Activity) must NOT falsely hit the fast path.
        FakeWindow newTarget = new FakeWindow();
        BgCall onNewTarget = new BgCall("bg-new-target",
                () -> s.setExcludeFromCapture(0, true, newTarget, ui, () -> newTarget));
        check(ui.awaitPostedAtLeast(postsBeforeFast + 1, 2000), "new target bypasses fast path and posts to UI");
        check(onNewTarget.awaitTimedWaiting(2000), "new target blocks until UI applies FLAG_SECURE");
        check(!newTarget.secure, "new target not marked secure before UI drain");
        eq(ui.drain(), 1, "UI drains enable for new target");
        check(onNewTarget.awaitDone(2000) && onNewTarget.result.get(), "new target enable succeeds after UI apply");
        check(newTarget.secure && newTarget.addCalls.get() == 1, "new target actually received setSecure(true)");

        // After syncToTarget on another recreated Target, fast path applies to that new Target.
        FakeWindow syncedTarget = new FakeWindow();
        s.syncToTarget(syncedTarget);
        check(syncedTarget.secure && syncedTarget.addCalls.get() == 1, "syncToTarget secures recreated target");
        int postsBeforeSyncedFast = ui.totalPosted();
        BgCall fastSynced = new BgCall("bg-fast-synced",
                () -> s.setExcludeFromCapture(0, true, syncedTarget, ui, () -> syncedTarget));
        check(fastSynced.awaitDone(2000) && fastSynced.result.get(), "synced target hits zero-blocking fast path");
        eq(ui.totalPosted(), postsBeforeSyncedFast, "synced target fast path does not post");

        // Off-UI disable does NOT block waiting for UI drain, and converges once drained.
        BgCall disable = new BgCall("bg-disable-async",
                () -> s.setExcludeFromCapture(0, false, syncedTarget, ui, () -> syncedTarget));
        check(disable.awaitDone(2000), "bg disable returns without waiting for UI drain");
        check(disable.result.get(), "bg disable returns true once enqueued");
        check(Boolean.FALSE.equals(s.desired()), "bg disable publishes desired=false");
        check(syncedTarget.secure, "bg disable does not mutate window before UI drain");
        eq(ui.drain(), 1, "UI drains disable runnable");
        check(!syncedTarget.secure && syncedTarget.clearCalls.get() == 1, "UI drain clears FLAG_SECURE");
    }

    private static void testTimeoutFailClosedAndRetryCoalescing() throws Exception {
        long timeoutNs = TimeUnit.MILLISECONDS.toNanos(25);
        WindowCaptureState s = new WindowCaptureState(timeoutNs);
        FakeWindow w = new FakeWindow();
        FakeUi ui = new FakeUi();

        long startNs = System.nanoTime();
        BgCall stalled = new BgCall("bg-timeout",
                () -> s.setExcludeFromCapture(0, true, w, ui, () -> w));
        check(stalled.awaitDone(2000), "bg enable exits on bounded timeout when UI never drains");
        long elapsedMs = TimeUnit.NANOSECONDS.toMillis(System.nanoTime() - startNs);
        check(stalled.error.get() == null, "timeout path throws no error");
        check(!stalled.result.get(), "timeout fails closed with false");
        check(Boolean.TRUE.equals(s.desired()), "timeout keeps desired=true");
        check(!w.secure, "window remains unprotected when UI did not drain");
        check(elapsedMs >= 15, "timeout waited at least bounded interval: " + elapsedMs + "ms");
        eq(ui.totalPosted(), 1, "initial timed-out call queued one runnable");
        eq(ui.queueSize(), 1, "queued runnable remains pending after timeout");

        // While the old runnable is still queued, a retry reuses the pending runnable without posting
        // a duplicate and succeeds once the UI thread drains it.
        WindowCaptureState longRetry = new WindowCaptureState(TimeUnit.MILLISECONDS.toNanos(300));
        FakeWindow lw = new FakeWindow();
        FakeUi lui = new FakeUi();
        BgCall timedOut = new BgCall("bg-timeout-reuse-1",
                () -> longRetry.setExcludeFromCapture(0, true, lw, lui, () -> lw));
        check(timedOut.awaitDone(2000) && !timedOut.result.get(), "timedOut call returned false");
        eq(lui.totalPosted(), 1, "timedOut call posted 1 runnable");

        // Trigger UI drain as soon as the retry enters wait; reuse the existing queued runnable.
        BgCall retry = new BgCall("bg-timeout-reuse-2",
                () -> longRetry.setExcludeFromCapture(0, true, lw, lui, () -> lw));
        check(retry.awaitTimedWaiting(2000), "retry enters wait reusing queued runnable");
        eq(lui.totalPosted(), 1, "retry does not enqueue duplicate runnable while pending");
        eq(lui.drain(), 1, "draining reused runnable once");
        check(retry.awaitDone(2000) && retry.result.get(), "retry returns true once reused runnable drains");
        check(lw.secure && lw.addCalls.get() == 1, "reused runnable applied FLAG_SECURE once");

        // Drain the first state's late runnable to confirm convergence.
        eq(ui.drain(), 1, "late UI drain runs queued enable");
        check(w.secure && w.addCalls.get() == 1, "late UI drain converges FLAG_SECURE");
    }

    private static void testDefaultConstructorTimeout() throws Exception {
        // Verify default constructor enforces the 150 ms bounded timeout when UI never drains.
        WindowCaptureState s = new WindowCaptureState();
        FakeWindow w = new FakeWindow();
        FakeUi ui = new FakeUi();

        long startNs = System.nanoTime();
        BgCall stalled = new BgCall("bg-default-timeout",
                () -> s.setExcludeFromCapture(0, true, w, ui, () -> w));
        check(stalled.awaitDone(5000), "default-constructor enable exits on bounded timeout");
        long elapsedMs = TimeUnit.NANOSECONDS.toMillis(System.nanoTime() - startNs);
        check(stalled.error.get() == null, "default timeout throws no error");
        check(!stalled.result.get(), "default timeout fails closed with false");
        check(!w.secure, "window remains unprotected when UI did not drain");
        check(elapsedMs >= 100, "default timeout waited near 150ms bound: " + elapsedMs + "ms");
        eq(ui.drain(), 1, "cleanup default timeout drain");
    }

    private static void testInterruptFailClosed() throws Exception {
        WindowCaptureState s = new WindowCaptureState(BARRIER_TIMEOUT_NS);
        FakeWindow w = new FakeWindow();
        FakeUi ui = new FakeUi();

        BgCall interrupted = new BgCall("bg-interrupt",
                () -> s.setExcludeFromCapture(0, true, w, ui, () -> w));
        check(ui.awaitPostedAtLeast(1, 2000), "interrupt test enqueued runnable");
        check(interrupted.awaitTimedWaiting(2000), "interrupt test entered wait");
        interrupted.thread.interrupt();
        check(interrupted.awaitDone(2000), "interrupted waiter returns promptly");
        check(interrupted.error.get() == null, "interrupt path throws no error");
        check(!interrupted.result.get(), "interrupted waiter fails closed with false");
        check(interrupted.interruptedAfter.get(), "interrupt status is restored on caller thread");
        eq(ui.drain(), 1, "cleanup drain");
    }

    private static void testTargetDiesBeforeDrain() throws Exception {
        WindowCaptureState s = new WindowCaptureState(BARRIER_TIMEOUT_NS);
        FakeWindow w = new FakeWindow();
        FakeUi ui = new FakeUi();

        // Target dies between enqueue and UI drain: waiter wakes promptly and gets false.
        BgCall enableOnDying = new BgCall("bg-dying-1",
                () -> s.setExcludeFromCapture(0, true, w, ui, () -> w));
        check(ui.awaitPostedAtLeast(1, 2000), "dying test 1 enqueued runnable");
        check(enableOnDying.awaitTimedWaiting(2000), "dying test 1 waiting");
        w.alive = false;
        eq(ui.drain(), 1, "drain runs after target destroyed");
        check(enableOnDying.awaitDone(2000), "waiter wakes promptly when target died");
        check(!enableOnDying.result.get(), "dead target at drain fails closed with false");
        eq(w.addCalls.get(), 0, "dead target is not touched on drain");

        // Even after a prior successful enable (appliedValue == TRUE), a new enable on a different
        // target that dies before drain must NOT be fooled by the stale applied generation.
        FakeWindow w2 = new FakeWindow();
        check(s.setExcludeFromCapture(0, true, w2, ui, () -> w2), "seed prior applied TRUE on UI thread");
        eq(w2.addCalls.get(), 1, "seeded addCalls");
        FakeWindow w3 = new FakeWindow();
        BgCall enableAfterPriorTrue = new BgCall("bg-dying-2",
                () -> s.setExcludeFromCapture(0, true, w3, ui, () -> w3));
        check(ui.awaitPostedAtLeast(2, 2000), "dying test 2 enqueued runnable");
        check(enableAfterPriorTrue.awaitTimedWaiting(2000), "dying test 2 waiting");
        w3.alive = false;
        eq(ui.drain(), 1, "drain 2 runs after w3 died");
        check(enableAfterPriorTrue.awaitDone(2000), "waiter 2 wakes promptly when w3 died");
        check(!enableAfterPriorTrue.result.get(), "stale prior TRUE must not satisfy dead-target enable");
        eq(w3.addCalls.get(), 0, "dead w3 is not touched on drain 2");
    }

    private static void testRapidToggleCoalescingAndInterleaving() throws Exception {
        WindowCaptureState s = new WindowCaptureState(BARRIER_TIMEOUT_NS);
        FakeWindow w = new FakeWindow();
        FakeUi ui = new FakeUi();

        // Case A: bg true waiting, concurrent bg false coalesces into same runnable -> UI applies false,
        // so the waiting true caller MUST get false (never mistake applied false for applied true).
        BgCall t1 = new BgCall("bg-coalesce-t1",
                () -> s.setExcludeFromCapture(0, true, w, ui, () -> w));
        check(ui.awaitPostedAtLeast(1, 2000), "t1 posted runnable");
        check(t1.awaitTimedWaiting(2000), "t1 waiting");
        BgCall f1 = new BgCall("bg-coalesce-f1",
                () -> s.setExcludeFromCapture(0, false, w, ui, () -> w));
        check(f1.awaitDone(2000) && f1.result.get(), "f1 coalesced disable returns true promptly");
        eq(ui.queueSize(), 1, "true -> false coalesces into single posted runnable");
        eq(ui.drain(), 1, "single coalesced runnable drained");
        check(t1.awaitDone(2000), "t1 wakes after coalesced false drain");
        check(!t1.result.get(), "t1 returns false because coalesced UI apply wrote false");
        check(Boolean.FALSE.equals(s.desired()) && !w.secure, "true -> false ends false");
        eq(w.addCalls.get(), 0, "coalesced true -> false never calls addFlags");
        eq(w.clearCalls.get(), 1, "coalesced true -> false calls clearFlags once");

        // Case B: bg true -> bg false -> bg true coalesces into single runnable applying true;
        // both true waiters succeed only after UI applies true.
        int postedBeforeB = ui.totalPosted();
        BgCall b1 = new BgCall("bg-tft-1",
                () -> s.setExcludeFromCapture(0, true, w, ui, () -> w));
        check(ui.awaitPostedAtLeast(postedBeforeB + 1, 2000), "b1 posted runnable");
        check(b1.awaitTimedWaiting(2000), "b1 waiting");
        BgCall b2 = new BgCall("bg-tft-2",
                () -> s.setExcludeFromCapture(0, false, w, ui, () -> w));
        check(b2.awaitDone(2000) && b2.result.get(), "b2 disable coalesced");
        BgCall b3 = new BgCall("bg-tft-3",
                () -> s.setExcludeFromCapture(0, true, w, ui, () -> w));
        check(b3.awaitTimedWaiting(2000), "b3 waiting on coalesced runnable");
        eq(ui.queueSize(), 1, "true -> false -> true coalesces into single runnable");
        eq(ui.drain(), 1, "single coalesced true runnable drained");
        check(b1.awaitDone(2000) && b1.result.get(), "b1 succeeds after coalesced true applied");
        check(b3.awaitDone(2000) && b3.result.get(), "b3 succeeds after coalesced true applied");
        check(w.secure && w.addCalls.get() == 1, "coalesced true -> false -> true calls addFlags once");

        // Reset to false so Case C starts from an unprotected window (no fast-path bypass).
        check(s.setExcludeFromCapture(0, false, w, ui, () -> w), "reset to false before Case C");

        // Case C: c1(true) overridden by c2(false) which starts executing R1(false); while R1 is in
        // setSecure(false), c3(true) enqueues R2(true). R1 finishes -> c1 gets false, c3 stays in
        // TIMED_WAITING until R2 finishes -> c3 gets true.
        int postedBeforeC = ui.totalPosted();
        CountDownLatch inFalseApply = new CountDownLatch(1);
        CountDownLatch allowFalseFinish = new CountDownLatch(1);
        w.onSetSecure = () -> {
            inFalseApply.countDown();
            try {
                allowFalseFinish.await(2, TimeUnit.SECONDS);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
        };

        BgCall c1 = new BgCall("bg-interleave-c1",
                () -> s.setExcludeFromCapture(0, true, w, ui, () -> w));
        check(ui.awaitPostedAtLeast(postedBeforeC + 1, 2000), "c1 posted R1");
        check(c1.awaitTimedWaiting(2000), "c1 waiting on R1");
        BgCall c2 = new BgCall("bg-interleave-c2",
                () -> s.setExcludeFromCapture(0, false, w, ui, () -> w));
        check(c2.awaitDone(2000) && c2.result.get(), "c2 coalesced false into R1");

        // Run R1 on a helper thread acting as UI thread so main test thread can orchestrate c3.
        Thread uiRunner = new Thread(() -> ui.drainOne(), "fake-ui-r1");
        uiRunner.setDaemon(true);
        uiRunner.start();
        check(inFalseApply.await(2, TimeUnit.SECONDS), "R1 entered setSecure(false)");

        // Now pendingApply is false, so c3 enqueues R2 while R1 is still running setSecure(false).
        BgCall c3 = new BgCall("bg-interleave-c3",
                () -> s.setExcludeFromCapture(0, true, w, ui, () -> w));
        check(ui.awaitPostedAtLeast(postedBeforeC + 2, 2000), "c3 enqueued R2 while R1 in flight");
        check(c3.awaitTimedWaiting(2000), "c3 waiting on R2");

        // Let R1 finish setSecure(false): c1 must wake with false, c3 must remain in TIMED_WAITING for R2.
        w.onSetSecure = null;
        allowFalseFinish.countDown();
        uiRunner.join(2000);
        check(c1.awaitDone(2000), "c1 woke when R1(false) completed");
        check(!c1.result.get(), "c1 returned false after R1 applied false");
        check(c3.awaitTimedWaiting(2000), "c3 stays in TIMED_WAITING until R2(true) runs");
        check(c3.done.getCount() == 1, "c3 has not returned before R2(true) runs");
        check(!w.secure, "window is false between R1 and R2");

        // Now run R2(true): c3 wakes with true and window is secure.
        check(ui.drainOne(), "R2 drained");
        check(c3.awaitDone(2000) && c3.result.get(), "c3 returned true once R2 applied true");
        check(w.secure, "window is secure after R2");
    }

    private static void testUiOverrideAheadOfQueuedDrain() throws Exception {
        WindowCaptureState s = new WindowCaptureState(BARRIER_TIMEOUT_NS);
        FakeWindow w = new FakeWindow();
        FakeUi ui = new FakeUi();

        BgCall bgTrue = new BgCall("bg-before-ui-override",
                () -> s.setExcludeFromCapture(0, true, w, ui, () -> w));
        check(ui.awaitPostedAtLeast(1, 2000), "bg true queued");
        check(bgTrue.awaitTimedWaiting(2000), "bg true waiting");

        // UI thread overrides to false BEFORE queued runnable drains.
        check(s.setExcludeFromCapture(0, false, w, ui, () -> w), "ui overrides to false before drain");
        check(!w.secure && Boolean.FALSE.equals(s.desired()), "ui override leaves window false");
        check(bgTrue.awaitDone(2000), "bg true wakes immediately on ui override");
        check(!bgTrue.result.get(), "bg true returns false after ui override to false");

        eq(ui.drain(), 1, "old queued runnable drains after ui override");
        check(!w.secure && Boolean.FALSE.equals(s.desired()), "old queued runnable does not revert window to true");
    }

    private static void testActivityHandoffAndSyncToTarget() throws Exception {
        WindowCaptureState s = new WindowCaptureState(BARRIER_TIMEOUT_NS);
        FakeUi ui = new FakeUi();
        FakeWindow actA = new FakeWindow();
        FakeWindow actB = new FakeWindow();
        FakeWindow[] active = { actA };

        // Activity A enqueues true off UI thread, then Activity B takes over and A is destroyed before drain ->
        // drain applies FLAG_SECURE to live Activity B, never touches A, and wakes caller with true.
        BgCall handoff = new BgCall("bg-handoff",
                () -> s.setExcludeFromCapture(0, true, actA, ui, () -> active[0]));
        check(ui.awaitPostedAtLeast(1, 2000), "Activity A bg enable queued");
        check(handoff.awaitTimedWaiting(2000), "Activity A bg enable waiting");
        actA.alive = false;
        active[0] = actB;
        eq(ui.drain(), 1, "drain after Activity B takes over");
        check(handoff.awaitDone(2000) && handoff.result.get(), "bg enable returns true after Activity B secures");
        check(!actA.secure && actA.addCalls.get() == 0, "destroyed Activity A is not touched");
        check(actB.secure && actB.addCalls.get() == 1, "live Activity B receives FLAG_SECURE on drain");

        // Activity recreation (onCreate) restores FLAG_SECURE when desired == TRUE, and wakes a pending
        // off-UI enable waiter even before the queued runnable drains.
        FakeWindow recreated = new FakeWindow();
        active[0] = recreated;
        int postedBeforeSync = ui.totalPosted();
        BgCall syncWake = new BgCall("bg-sync-wake",
                () -> s.setExcludeFromCapture(0, true, recreated, ui, () -> active[0]));
        check(ui.awaitPostedAtLeast(postedBeforeSync + 1, 2000), "syncWake enqueued runnable");
        check(syncWake.awaitTimedWaiting(2000), "syncWake waiting");
        s.syncToTarget(recreated);
        check(recreated.secure && recreated.addCalls.get() == 1, "syncToTarget applies FLAG_SECURE");
        check(syncWake.awaitDone(2000) && syncWake.result.get(), "syncToTarget wakes pending enable with true");
        eq(ui.drain(), 1, "cleanup queued runnable after syncToTarget");

        // Activity resume (onResume) clears FLAG_SECURE when explicitly set to FALSE.
        check(s.setExcludeFromCapture(0, false, recreated, ui, () -> active[0]), "disable while active");
        FakeWindow resumed = new FakeWindow();
        resumed.secure = true;
        s.syncToTarget(resumed);
        check(!resumed.secure, "onResume clears stale FLAG_SECURE when desired is FALSE");
        eq(resumed.clearCalls.get(), 1, "onResume calls clearFlags");
    }

    private static void testSetSecureExceptionFailClosed() throws Exception {
        // Case 1: applyPending throws RuntimeException -> propagates and wakes waiter with false.
        WindowCaptureState s = new WindowCaptureState(BARRIER_TIMEOUT_NS);
        FakeWindow w = new FakeWindow();
        w.throwOnSet = new RuntimeException("boom");
        FakeUi ui = new FakeUi();

        BgCall failing = new BgCall("bg-exception",
                () -> s.setExcludeFromCapture(0, true, w, ui, () -> w));
        check(ui.awaitPostedAtLeast(1, 2000), "exception test enqueued runnable");
        check(failing.awaitTimedWaiting(2000), "exception test waiting");

        boolean caught = false;
        try {
            ui.drain();
        } catch (RuntimeException e) {
            caught = "boom".equals(e.getMessage());
        }
        check(caught, "applyPending does not swallow setSecure RuntimeException");
        check(failing.awaitDone(2000), "waiter wakes promptly on applyPending exception");
        check(!failing.result.get(), "applyPending exception fails closed with false");

        // Case 2: UI-thread direct call throws RuntimeException while a non-UI caller is waiting ->
        // propagates on UI thread and wakes concurrent non-UI waiter immediately with false.
        WindowCaptureState s2 = new WindowCaptureState(BARRIER_TIMEOUT_NS);
        FakeWindow w2 = new FakeWindow();
        FakeUi ui2 = new FakeUi();
        BgCall waitingBg = new BgCall("bg-wait-ui-exception",
                () -> s2.setExcludeFromCapture(0, true, w2, ui2, () -> w2));
        check(ui2.awaitPostedAtLeast(1, 2000), "ui-exception test enqueued runnable");
        check(waitingBg.awaitTimedWaiting(2000), "ui-exception test bg waiter blocked");

        w2.throwOnSet = new RuntimeException("ui-boom");
        boolean uiCaught = false;
        try {
            s2.setExcludeFromCapture(0, true, w2, ui2, () -> w2);
        } catch (RuntimeException e) {
            uiCaught = "ui-boom".equals(e.getMessage());
        }
        check(uiCaught, "UI-thread setExcludeFromCapture does not swallow setSecure exception");
        check(waitingBg.awaitDone(2000), "bg waiter wakes promptly when UI-thread setSecure throws");
        check(!waitingBg.result.get(), "bg waiter fails closed with false when UI-thread setSecure throws");
        w2.throwOnSet = null;
        eq(ui2.drain(), 1, "cleanup queued runnable after UI exception");
    }

    private static void testSetSecureReturnsFalseFailClosed() throws Exception {
        // Case 1: UI-thread setSecure returns false -> returns false, wakes concurrent bg waiter with false,
        // and does not populate the fast path.
        WindowCaptureState s = new WindowCaptureState(BARRIER_TIMEOUT_NS);
        FakeWindow w = new FakeWindow();
        FakeUi ui = new FakeUi();

        BgCall waiter = new BgCall("bg-wait-ui-false",
                () -> s.setExcludeFromCapture(0, true, w, ui, () -> w));
        check(ui.awaitPostedAtLeast(1, 2000), "ui-false test enqueued runnable");
        check(waiter.awaitTimedWaiting(2000), "ui-false test bg waiter blocked");

        w.allowSetSecure = false;
        check(!s.setExcludeFromCapture(0, true, w, ui, () -> w), "UI-thread setSecure=false returns false");
        check(waiter.awaitDone(2000), "bg waiter wakes promptly on UI-thread setSecure=false");
        check(!waiter.result.get(), "bg waiter gets false when UI-thread setSecure returns false");
        eq(ui.drain(), 1, "cleanup queued runnable");

        // Case 2: applyPending sees setSecure return false -> wakes waiter with false and clears fast path.
        WindowCaptureState s2 = new WindowCaptureState(BARRIER_TIMEOUT_NS);
        FakeWindow w2 = new FakeWindow();
        FakeUi ui2 = new FakeUi();
        check(s2.setExcludeFromCapture(0, true, w2, ui2, () -> w2), "seed initial true on w2");

        // Switch to w3 where setSecure returns false even though isAlive() is true.
        FakeWindow w3 = new FakeWindow();
        w3.allowSetSecure = false;
        BgCall bgApplyFalse = new BgCall("bg-apply-false",
                () -> s2.setExcludeFromCapture(0, true, w3, ui2, () -> w3));
        check(ui2.awaitPostedAtLeast(1, 2000), "apply-false enqueued runnable");
        check(bgApplyFalse.awaitTimedWaiting(2000), "apply-false waiting");
        eq(ui2.drain(), 1, "drain apply-false runnable");
        check(bgApplyFalse.awaitDone(2000), "apply-false waiter wakes promptly");
        check(!bgApplyFalse.result.get(), "applyPending setSecure=false fails closed with false");

        // Subsequent call on w2 must NOT falsely hit the fast path because appliedTargetIdentity was cleared.
        int postsAfterFail = ui2.totalPosted();
        BgCall afterFail = new BgCall("bg-after-false-no-fastpath",
                () -> s2.setExcludeFromCapture(0, true, w2, ui2, () -> w2));
        check(ui2.awaitPostedAtLeast(postsAfterFail + 1, 2000), "failed setSecure clears fast-path identity");
        eq(ui2.drain(), 1, "drain recovery on w2");
        check(afterFail.awaitDone(2000) && afterFail.result.get(), "recovery on w2 succeeds");

        // Case 3: syncToTarget sees setSecure return false -> wakes pending bg waiter with false.
        WindowCaptureState s3 = new WindowCaptureState(BARRIER_TIMEOUT_NS);
        FakeWindow w4 = new FakeWindow();
        FakeUi ui3 = new FakeUi();
        BgCall syncFalseWaiter = new BgCall("bg-sync-false",
                () -> s3.setExcludeFromCapture(0, true, w4, ui3, () -> w4));
        check(ui3.awaitPostedAtLeast(1, 2000), "sync-false enqueued runnable");
        check(syncFalseWaiter.awaitTimedWaiting(2000), "sync-false waiting");
        w4.allowSetSecure = false;
        s3.syncToTarget(w4);
        check(syncFalseWaiter.awaitDone(2000), "syncToTarget setSecure=false wakes pending waiter");
        check(!syncFalseWaiter.result.get(), "syncToTarget setSecure=false fails closed with false");
        eq(ui3.drain(), 1, "cleanup sync-false runnable");
    }
}
