package dev.invar;

import java.util.ArrayDeque;
import java.util.Queue;

/**
 * Pure-JDK tests for {@link WindowCaptureState}: tri-state preservation of external FLAG_SECURE,
 * FLAG_SECURE add/clear, idempotency, invalid wid, missing/dead Activity handling, UI vs non-UI
 * thread dispatch, rapid toggle coalescing, UI override ahead of queued drain, Activity handoff
 * before drain, failed UI post isolation/recovery, and Activity recreation/resume synchronization.
 */
public final class WindowCaptureStateTest {
    private static int failed;

    private static final class FakeWindow implements WindowCaptureState.WindowTarget {
        boolean alive = true;
        boolean secure;
        int addCalls;
        int clearCalls;

        @Override
        public boolean isAlive() {
            return alive;
        }

        @Override
        public void setSecure(boolean exclude) {
            if (exclude) {
                addCalls++;
                secure = true;
            } else {
                clearCalls++;
                secure = false;
            }
        }
    }

    private static final class FakeUi implements WindowCaptureState.UiDispatcher {
        boolean uiThread;
        boolean allowPost = true;
        final Queue<Runnable> queue = new ArrayDeque<>();

        @Override
        public boolean isUiThread() {
            return uiThread;
        }

        @Override
        public boolean post(Runnable action) {
            if (!allowPost) return false;
            queue.add(action);
            return true;
        }

        int drain() {
            int n = 0;
            while (!queue.isEmpty()) {
                queue.poll().run();
                n++;
            }
            return n;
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

    public static void main(String[] args) {
        WindowCaptureState s = new WindowCaptureState();
        FakeWindow w = new FakeWindow();
        FakeUi ui = new FakeUi();
        FakeWindow[] active = { w };

        // Default state is null (unset); syncToTarget must NOT clear externally configured FLAG_SECURE.
        check(s.desired() == null, "default desired is null");
        FakeWindow externalSecure = new FakeWindow();
        externalSecure.secure = true;
        s.syncToTarget(externalSecure);
        check(externalSecure.secure, "unset syncToTarget preserves external FLAG_SECURE");
        eq(externalSecure.addCalls, 0, "unset syncToTarget does not call addFlags");
        eq(externalSecure.clearCalls, 0, "unset syncToTarget does not call clearFlags");

        // Invalid wid returns false and does not mutate state or touch the window.
        ui.uiThread = true;
        check(!s.setExcludeFromCapture(-1, true, w, ui, () -> active[0]), "negative wid returns false");
        check(!s.setExcludeFromCapture(1, true, w, ui, () -> active[0]), "secondary wid 1 returns false");
        check(!s.setExcludeFromCapture(99, true, w, ui, () -> active[0]), "unknown wid 99 returns false");
        check(s.desired() == null, "invalid wid leaves desired null");
        eq(w.addCalls, 0, "invalid wid does not add flag");
        eq(w.clearCalls, 0, "invalid wid does not clear flag");

        // Null or dead Activity/window returns false and does not mutate state.
        check(!s.setExcludeFromCapture(0, true, null, ui, () -> null), "null target returns false");
        w.alive = false;
        check(!s.setExcludeFromCapture(0, true, w, ui, () -> active[0]), "dead target returns false");
        check(s.desired() == null, "dead target leaves desired null");
        eq(w.addCalls, 0, "dead target does not add flag");
        w.alive = true;

        // First ui.post failure when desired is null leaves state untouched and invisible to syncToTarget,
        // and subsequent dispatch succeeds once posting recovers.
        ui.uiThread = false;
        ui.allowPost = false;
        check(!s.setExcludeFromCapture(0, true, w, ui, () -> active[0]), "initial failed ui.post returns false");
        check(s.desired() == null, "initial failed ui.post keeps desired null");
        s.syncToTarget(externalSecure);
        check(externalSecure.secure && externalSecure.clearCalls == 0 && externalSecure.addCalls == 0,
                "syncToTarget does not observe failed post state");
        ui.allowPost = true;
        check(s.setExcludeFromCapture(0, true, w, ui, () -> active[0]), "recovery bg post succeeds");
        eq(ui.queue.size(), 1, "recovery bg post enqueues runnable");
        eq(ui.drain(), 1, "recovery runnable drained");
        check(Boolean.TRUE.equals(s.desired()) && w.secure, "recovery runnable applies FLAG_SECURE");
        eq(w.addCalls, 1, "recovery enable calls addFlags once");

        // UI thread: repeat enable (idempotent), disable, repeat disable (idempotent).
        ui.uiThread = true;
        check(s.setExcludeFromCapture(0, true, w, ui, () -> active[0]), "repeat enable is idempotent and true");
        check(Boolean.TRUE.equals(s.desired()) && w.secure, "repeat enable keeps FLAG_SECURE");
        eq(w.addCalls, 2, "repeat enable reapplies flag");

        check(s.setExcludeFromCapture(0, false, w, ui, () -> active[0]), "ui thread disable returns true");
        check(Boolean.FALSE.equals(s.desired()), "state is FALSE after disable");
        check(!w.secure, "window cleared FLAG_SECURE after disable");
        eq(w.clearCalls, 1, "clearFlags called once");

        check(s.setExcludeFromCapture(0, false, w, ui, () -> active[0]), "repeat disable is idempotent and true");
        check(Boolean.FALSE.equals(s.desired()) && !w.secure, "repeat disable keeps clear");
        eq(w.clearCalls, 2, "repeat disable reapplies clear");

        // Non-UI thread rapid coalescing: true -> false (distinct start/end values) applies final false.
        ui.uiThread = false;
        check(s.setExcludeFromCapture(0, true, w, ui, () -> active[0]), "bg enable returns true");
        check(Boolean.TRUE.equals(s.desired()), "bg enable updates desired immediately");
        check(!w.secure, "bg enable does not touch window off UI thread");
        eq(ui.queue.size(), 1, "bg enable posts one UI runnable");
        check(s.setExcludeFromCapture(0, false, w, ui, () -> active[0]), "bg rapid disable returns true");
        eq(ui.queue.size(), 1, "true -> false coalesces into single posted runnable");
        eq(ui.drain(), 1, "single coalesced runnable drained");
        check(Boolean.FALSE.equals(s.desired()) && !w.secure, "true -> false coalescing ends false");
        eq(w.addCalls, 2, "coalesced true -> false never calls addFlags");
        eq(w.clearCalls, 3, "coalesced true -> false calls clearFlags once");

        // Non-UI thread rapid coalescing: true -> false -> true applies final true.
        check(s.setExcludeFromCapture(0, true, w, ui, () -> active[0]), "bg enable 2 returns true");
        check(s.setExcludeFromCapture(0, false, w, ui, () -> active[0]), "bg disable 2 returns true");
        check(s.setExcludeFromCapture(0, true, w, ui, () -> active[0]), "bg re-enable 2 returns true");
        eq(ui.queue.size(), 1, "true -> false -> true coalesces into single runnable");
        eq(ui.drain(), 1, "coalesced enable runnable drained");
        check(w.secure, "drained runnable applies latest desired state (true)");
        eq(w.addCalls, 3, "coalesced enable calls addFlags once");

        // Background enqueue true, then UI thread overrides to false BEFORE drain -> drain must NOT revert to true.
        check(s.setExcludeFromCapture(0, false, w, ui, () -> active[0]), "reset to false via bg");
        eq(ui.drain(), 1, "drain reset");
        check(!w.secure, "window is false before interleaving test");
        check(s.setExcludeFromCapture(0, true, w, ui, () -> active[0]), "bg enqueues true");
        eq(ui.queue.size(), 1, "bg true queued");
        ui.uiThread = true;
        check(s.setExcludeFromCapture(0, false, w, ui, () -> active[0]), "ui overrides to false before drain");
        check(!w.secure && Boolean.FALSE.equals(s.desired()), "ui override leaves window false");
        eq(ui.drain(), 1, "old queued runnable drains after ui override");
        check(!w.secure && Boolean.FALSE.equals(s.desired()), "old queued runnable does not revert window to true");

        // Failed ui.post after desired is already FALSE preserves FALSE without clobbering.
        ui.uiThread = false;
        ui.allowPost = false;
        check(!s.setExcludeFromCapture(0, true, w, ui, () -> active[0]), "failed ui.post returns false");
        check(Boolean.FALSE.equals(s.desired()), "failed ui.post preserves prior FALSE");
        ui.allowPost = true;

        // Activity A enqueues true off UI thread, then Activity B takes over and A is destroyed before drain ->
        // drain applies FLAG_SECURE to live Activity B and never touches destroyed Activity A.
        FakeWindow actA = new FakeWindow();
        FakeWindow actB = new FakeWindow();
        active[0] = actA;
        check(s.setExcludeFromCapture(0, true, actA, ui, () -> active[0]), "bg enable on Activity A");
        eq(ui.queue.size(), 1, "Activity A bg enable queued");
        actA.alive = false;
        active[0] = actB;
        eq(ui.drain(), 1, "drain after Activity B takes over");
        check(!actA.secure && actA.addCalls == 0, "destroyed Activity A is not touched");
        check(actB.secure && actB.addCalls == 1, "live Activity B receives FLAG_SECURE on drain");

        // Activity recreation (onCreate) restores FLAG_SECURE when desired == TRUE.
        FakeWindow recreatedSecure = new FakeWindow();
        active[0] = recreatedSecure;
        s.syncToTarget(recreatedSecure);
        check(recreatedSecure.secure, "recreated Activity restores FLAG_SECURE");
        eq(recreatedSecure.addCalls, 1, "recreated Activity calls addFlags once");

        // Activity resume (onResume) clears FLAG_SECURE when explicitly set to FALSE.
        ui.uiThread = true;
        check(s.setExcludeFromCapture(0, false, recreatedSecure, ui, () -> active[0]), "disable while active");
        FakeWindow resumed = new FakeWindow();
        resumed.secure = true;
        s.syncToTarget(resumed);
        check(!resumed.secure, "onResume clears stale FLAG_SECURE when desired is FALSE");
        eq(resumed.clearCalls, 1, "onResume calls clearFlags");

        // Posted runnable safely no-ops if active target died before UI drain.
        ui.uiThread = false;
        check(s.setExcludeFromCapture(0, true, recreatedSecure, ui, () -> active[0]), "bg enable before destroy");
        recreatedSecure.alive = false;
        eq(ui.drain(), 1, "drain runs after target destroyed");
        eq(recreatedSecure.addCalls, 1, "dead target is not touched on drain");

        if (failed > 0) {
            System.err.println("WindowCaptureStateTest: " + failed + " failed");
            System.exit(1);
        }
        System.out.println("WindowCaptureStateTest: ok");
    }
}
