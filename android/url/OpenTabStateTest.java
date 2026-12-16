package dev.invar;

import java.util.concurrent.atomic.AtomicInteger;

/** Host-independent JVM unit tests for {@link OpenTabState}. */
public final class OpenTabStateTest {
    private static int failures;

    private static void expect(String name, Object got, Object want) {
        if (got == null ? want != null : !got.equals(want)) {
            System.err.println("FAIL " + name + ": got=" + got + " want=" + want);
            failures++;
        }
    }

    private static int openOk(OpenTabState s) {
        AtomicInteger out = new AtomicInteger();
        boolean ok = s.tryOpen(g -> {
            out.set(g);
            return true;
        });
        expect("tryOpen ok", ok, true);
        return out.get();
    }

    public static void main(String[] args) {
        // 1. Idle close is a no-op and snapshotActiveGen returns 0.
        OpenTabState idle = new OpenTabState();
        expect("idle snapshot is 0", idle.snapshotActiveGen(), 0);
        expect("idle close while paused", idle.requestClose(0, false), 0);
        expect("idle close while resumed", idle.requestClose(1, true), 0);
        expect("idle pause returns 0", idle.onActivityPause(), 0);

        // 2. Normal flow: open -> launched while resumed (LAUNCHING) -> onPause (PAUSED) -> close brings app forward.
        OpenTabState normal = new OpenTabState();
        int g1 = openOk(normal);
        expect("g1 snapshot matches", normal.snapshotActiveGen(), g1);
        expect("g1 wanted before launch", normal.isStillWanted(g1), true);
        expect("g1 launched while resumed does not immediately front", normal.markCustomTabLaunched(g1, true), false);
        expect("g1 no longer pending after launch", normal.isStillWanted(g1), false);
        expect("g1 onPause transitions to PAUSED without front", normal.onActivityPause(), 0);
        int front1 = normal.requestClose(g1, false);
        expect("close while PAUSED returns gen", front1, g1);
        expect("consumeFrontRequest succeeds once while paused", normal.consumeFrontRequest(front1, false), true);
        expect("consumeFrontRequest is single-use", normal.consumeFrontRequest(front1, false), false);
        expect("repeated close is idempotent", normal.requestClose(g1, false), 0);

        // 3. Deferred close while LAUNCHING (startActivity ran, onPause hasn't fired yet):
        //    requestClose(g, true) defers, then onActivityPause() returns g and arms consumeFrontRequest.
        OpenTabState launchingClose = new OpenTabState();
        int g2 = openOk(launchingClose);
        expect("g2 launched while resumed", launchingClose.markCustomTabLaunched(g2, true), false);
        expect("close while LAUNCHING & resumed defers", launchingClose.requestClose(g2, true), 0);
        int front2 = launchingClose.onActivityPause();
        expect("onPause redeems deferred close", front2, g2);
        expect("consumeFrontRequest succeeds for deferred close", launchingClose.consumeFrontRequest(front2, false), true);
        expect("subsequent onPause is no-op", launchingClose.onActivityPause(), 0);

        // 4. Close while LAUNCHING when activity is already paused (!isResumed) returns gen immediately.
        OpenTabState launchingPaused = new OpenTabState();
        int g3 = openOk(launchingPaused);
        launchingPaused.markCustomTabLaunched(g3, true);
        int front3 = launchingPaused.requestClose(g3, false);
        expect("close while LAUNCHING & paused returns gen", front3, g3);
        expect("consumeFrontRequest blocked if activity resumed before runnable runs",
                launchingPaused.consumeFrontRequest(front3, true), false);

        // 5. onActivityResume clears LAUNCHING/PAUSED and pendingFrontGen, but preserves PENDING.
        OpenTabState resumed = new OpenTabState();
        int g4 = openOk(resumed);
        resumed.onActivityResume();
        expect("resume preserves PENDING", resumed.isStillWanted(g4), true);
        resumed.markCustomTabLaunched(g4, false);
        resumed.onActivityResume();
        expect("close after resume is no-op", resumed.requestClose(g4, false), 0);

        // 6. Close while PENDING cancels isStillWanted and does not front.
        OpenTabState queued = new OpenTabState();
        int g5 = openOk(queued);
        expect("queued close returns 0", queued.requestClose(g5, false), 0);
        expect("queued launch cancelled", queued.isStillWanted(g5), false);
        expect("stale launch mark after close does not arm", queued.markCustomTabLaunched(g5, false), false);
        expect("subsequent close stays 0", queued.requestClose(g5, false), 0);

        // 7. Fallback to external ACTION_VIEW keeps isStillWanted true until launch finishes or close cancels it,
        //    while close never brings MainActivity forward because markCustomTabLaunched was never called.
        OpenTabState fallback = new OpenTabState();
        int g6 = openOk(fallback);
        expect("fallback remains wanted while queued/falling back", fallback.isStillWanted(g6), true);
        expect("close during/after external fallback returns 0", fallback.requestClose(g6, false), 0);
        expect("close clears isStillWanted for pending fallback", fallback.isStillWanted(g6), false);

        // 8. markLaunchEnded returns true only for active pending gen (prevents stale failure callbacks).
        OpenTabState failed = new OpenTabState();
        int g7a = openOk(failed);
        int g7b = openOk(failed);
        expect("stale g7a markLaunchEnded returns false", failed.markLaunchEnded(g7a), false);
        expect("g7b stays pending", failed.isStillWanted(g7b), true);
        expect("active g7b markLaunchEnded returns true", failed.markLaunchEnded(g7b), true);
        expect("second g7b markLaunchEnded returns false", failed.markLaunchEnded(g7b), false);

        // 9. invalidate() (e.g. WebAuth takeover) cancels pending, active, and pendingFrontGen.
        OpenTabState inv = new OpenTabState();
        int g8 = openOk(inv);
        inv.markCustomTabLaunched(g8, false);
        int front8 = inv.requestClose(g8, false);
        expect("front8 armed before invalidate", front8, g8);
        inv.invalidate();
        expect("invalidate blocks pending front8", inv.consumeFrontRequest(front8, false), false);
        int g9 = openOk(inv);
        expect("g9 > g8 after invalidate", g9 > g8, true);
        inv.invalidate();
        expect("invalidate cancels PENDING g9", inv.isStillWanted(g9), false);

        // 10. Idle snapshot (0) followed by open(B) -> delayed requestClose(0, false) does not cancel B.
        OpenTabState staleIdle = new OpenTabState();
        int snap0 = staleIdle.snapshotActiveGen();
        expect("snap0 is 0", snap0, 0);
        int gB1 = openOk(staleIdle);
        expect("delayed close(0) returns 0", staleIdle.requestClose(snap0, false), 0);
        expect("B remains wanted after stale close(0)", staleIdle.isStillWanted(gB1), true);

        // 11. open(A) -> snapA -> open(B) -> delayed requestClose(snapA, false) does not cancel B.
        OpenTabState staleA = new OpenTabState();
        int gA = openOk(staleA);
        int snapA = staleA.snapshotActiveGen();
        expect("snapA matches gA", snapA, gA);
        int gB2 = openOk(staleA);
        expect("delayed close(snapA) returns 0", staleA.requestClose(snapA, false), 0);
        expect("B remains wanted after stale close(snapA)", staleA.isStillWanted(gB2), true);

        // 12. Atomic tryOpen failure leaves A intact in PAUSED, and onActivityResume clears A without reviving it.
        OpenTabState atomicFail = new OpenTabState();
        int gOld = openOk(atomicFail);
        atomicFail.markCustomTabLaunched(gOld, false);
        AtomicInteger rejectedGen = new AtomicInteger();
        boolean enqOk = atomicFail.tryOpen(g -> {
            rejectedGen.set(g);
            return false;
        });
        expect("failed tryOpen returns false", enqOk, false);
        expect("rejected gen not wanted", atomicFail.isStillWanted(rejectedGen.get()), false);
        expect("A remains active after failed tryOpen", atomicFail.snapshotActiveGen(), gOld);
        atomicFail.onActivityResume();
        expect("onActivityResume clears A to IDLE", atomicFail.snapshotActiveGen(), 0);
        expect("A cannot be closed after resume", atomicFail.requestClose(gOld, false), 0);

        // Also verify closing A directly after failed tryOpen (before resume) still works.
        OpenTabState atomicFailClose = new OpenTabState();
        int gOld2 = openOk(atomicFailClose);
        atomicFailClose.markCustomTabLaunched(gOld2, false);
        expect("failed tryOpen returns false", atomicFailClose.tryOpen(g -> false), false);
        expect("closing A directly after failed tryOpen returns A", atomicFailClose.requestClose(gOld2, false), gOld2);

        if (failures != 0) throw new AssertionError(failures + " OpenTabState test(s) failed");
        System.out.println("OpenTabState tests passed");
    }
}
