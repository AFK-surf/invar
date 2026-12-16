package dev.invar;

import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Deque;
import java.util.List;

/**
 * Deterministic interleaving tests for {@link DriveScheduler} + native generation-scoped stop/draw contract
 * (plain JVM, no Android).
 * Covers:
 * 1. Delayed GL thread coalescing handOver's requestRender with the first drive vsync.
 * 2. Handover B starting while Handover A's Choreographer callback / abort is still in flight.
 * 3. Main thread obtaining stop permission (act==2) for A, pausing before JNI while B starts, then resuming driveStopGen(A).
 * 4. GL thread taking Pending(A, tA), pausing before JNI while B starts, then resuming drawDrive(A, tA).
 */
public final class DriveSchedulerTest {
    private static int failures;

    private static void check(String what, boolean ok, String detail) {
        System.out.println((ok ? "ok   " : "FAIL ") + what + (detail.isEmpty() ? "" : ": " + detail));
        if (!ok) failures++;
    }

    /** Models android_host.c's drive_mu-protected native generation state (drive_gen, driveStopGen, drawDrive). */
    private static final class FakeNativeDrive {
        long gen;
        boolean active;
        double untilMs;
        final List<Double> drawnAt = new ArrayList<>();

        long start(double until) {
            gen++;
            active = true;
            untilMs = until;
            return gen;
        }

        void stopGen(long expectedGen) {
            if (gen == expectedGen) {
                active = false;
                gen++;
            }
        }

        int drawDrive(long expectedGen, double atMs) {
            if (gen != expectedGen) return -1;
            if (!active || atMs >= untilMs) {
                active = false;
                gen++;
                return 0;
            }
            drawnAt.add(atMs);
            return 1;
        }
    }

    /** Case 1: GL thread delayed taking handover frame coalesces handOver + drive vsync. */
    private static void coalescedHandOverReSchedulesCase() {
        DriveScheduler s = new DriveScheduler();
        FakeNativeDrive nat = new FakeNativeDrive();
        Deque<Long> postedVsyncs = new ArrayDeque<>();
        int drawnAlone = 0;
        boolean appWoken = false;

        long g1 = nat.start(160.0);
        long deferred = s.start(true, g1);
        long post1 = s.afterHandOver(nat.active);
        if (post1 > 0L) postedVsyncs.addLast(post1);

        // Before GL runs drawOnGl for the handover frame, vsync 1 fires and coalesces requestRender().
        long cb1 = postedVsyncs.removeFirst();
        int act1 = s.onVsync(cb1, 100_000_000L, 116_666_667L, nat.active, false);

        // Now GL thread finally consumes the handover app frame (t.took == true).
        long rearm = s.onAppFrameDrawn(nat.active, false);
        if (rearm > 0L) postedVsyncs.addLast(rearm);

        long tNs = 116_666_667L;
        for (int step = 0; step < 10 && !postedVsyncs.isEmpty(); step++) {
            long cb = postedVsyncs.removeFirst();
            int act = s.onVsync(cb, tNs, tNs + 16_666_667L, nat.active, false);
            if (act == 1) {
                DriveScheduler.Pending p = s.takePending();
                if (p != null) {
                    int res = nat.drawDrive(p.gen, p.vsyncNs / 1e6);
                    if (res == 1) {
                        drawnAlone++;
                        long next = s.afterDriveDrawn(p.gen, nat.active, false);
                        if (next > 0L) postedVsyncs.addLast(next);
                    } else if (res == 0) {
                        appWoken = true;
                    }
                }
            }
            tNs += 16_666_667L;
        }

        check("coalesced handOver + drive vsync re-schedules, completes slide, and wakes app",
                deferred == 0L && post1 == g1 && act1 == 1 && rearm == g1 && drawnAlone == 3 && appWoken,
                "post1=" + post1 + " act1=" + act1 + " rearm=" + rearm + " drawn=" + drawnAlone + " woken=" + appWoken);
    }

    /** Case 2: Handover B starts while Handover A's Choreographer callback / abort is still in flight. */
    private static void staleGenerationCannotStallNewHandOverCase() {
        DriveScheduler s = new DriveScheduler();
        FakeNativeDrive nat = new FakeNativeDrive();
        Deque<Long> postedVsyncs = new ArrayDeque<>();

        long gA = nat.start(300.0);
        s.start(true, gA);
        long postA = s.afterHandOver(nat.active);
        if (postA > 0L) postedVsyncs.addLast(postA);

        long gB = nat.start(250.0);
        s.start(true, gB);
        long postB = s.afterHandOver(nat.active);
        if (postB > 0L) postedVsyncs.addLast(postB);

        s.abortPost(postA);
        long cbA = postedVsyncs.removeFirst();
        int actA = s.onVsync(cbA, 200_000_000L, 216_666_667L, nat.active, false);
        DriveScheduler.Pending stalePending = s.takePending();

        int drawnB = 0;
        boolean appWoken = false;
        long tNs = 216_666_667L;
        for (int step = 0; step < 10 && !postedVsyncs.isEmpty(); step++) {
            long cb = postedVsyncs.removeFirst();
            int act = s.onVsync(cb, tNs, tNs + 16_666_667L, nat.active, false);
            if (act == 1) {
                DriveScheduler.Pending p = s.takePending();
                if (p != null) {
                    int res = nat.drawDrive(p.gen, p.vsyncNs / 1e6);
                    if (res == 1) {
                        drawnB++;
                        long next = s.afterDriveDrawn(p.gen, nat.active, false);
                        if (next > 0L) postedVsyncs.addLast(next);
                    } else if (res == 0) {
                        appWoken = true;
                    }
                }
            }
            tNs += 16_666_667L;
        }

        check("stale generation A callback/abort does not block or clear handover B",
                postA == gA && postB == gB && actA == 0 && stalePending == null && drawnB == 2 && appWoken,
                "postA=" + postA + " postB=" + postB + " actA=" + actA + " drawnB=" + drawnB + " woken=" + appWoken);
    }

    /**
     * Case 3: Main thread gets stop permission (act == 2) for A, pauses before JNI while app thread starts B,
     * then resumes and calls driveStopGen(A). B must stay active, complete its slide, and wake the app.
     */
    private static void staleStopPausedBeforeJniCannotKillNewHandOverCase() {
        DriveScheduler s = new DriveScheduler();
        FakeNativeDrive nat = new FakeNativeDrive();
        Deque<Long> postedVsyncs = new ArrayDeque<>();

        long gA = nat.start(500.0);
        s.start(true, gA);
        long postA = s.afterHandOver(nat.active);

        // Main thread sees appWanted=true for A -> returns act==2, pauses BEFORE calling Native.driveStopGen(gA).
        int actStopA = s.onVsync(postA, 100_000_000L, 116_666_667L, nat.active, true);

        // App thread runs its frame and starts Handover B before main thread enters JNI.
        long gB = nat.start(150.0);
        s.start(true, gB);
        long postB = s.afterHandOver(nat.active);
        if (postB > 0L) postedVsyncs.addLast(postB);

        // Main thread now resumes and executes its delayed Native.driveStopGen(gA).
        nat.stopGen(postA);
        boolean bStillActive = nat.active;

        int drawnB = 0;
        boolean appWoken = false;
        long tNs = 116_666_667L;
        for (int step = 0; step < 10 && !postedVsyncs.isEmpty(); step++) {
            long cb = postedVsyncs.removeFirst();
            int act = s.onVsync(cb, tNs, tNs + 16_666_667L, nat.active, false);
            if (act == 1) {
                DriveScheduler.Pending p = s.takePending();
                if (p != null) {
                    int res = nat.drawDrive(p.gen, p.vsyncNs / 1e6);
                    if (res == 1) {
                        drawnB++;
                        long next = s.afterDriveDrawn(p.gen, nat.active, false);
                        if (next > 0L) postedVsyncs.addLast(next);
                    } else if (res == 0) {
                        appWoken = true;
                    }
                }
            }
            tNs += 16_666_667L;
        }

        check("delayed driveStopGen(A) after handover B starts leaves B active and completes cleanly",
                actStopA == 2 && bStillActive && drawnB == 2 && appWoken,
                "actStopA=" + actStopA + " bStillActive=" + bStillActive + " drawnB=" + drawnB + " woken=" + appWoken);
    }

    /**
     * Case 4: GL thread takes Pending(A, tA=500ms) and pauses before JNI while app thread starts B (until=250ms).
     * When GL resumes and calls drawDrive(A, 500ms), native rejects it as stale (-1): B is NOT drawn with tA,
     * telemetry is NOT polluted with tA, and B draws with its own timestamps and wakes the app.
     */
    private static void staleDrawPausedBeforeJniCannotDrawNewHandOverWithOldTimeCase() {
        DriveScheduler s = new DriveScheduler();
        FakeNativeDrive nat = new FakeNativeDrive();
        FrameTelemetry telemetry = new FrameTelemetry();
        Deque<Long> postedVsyncs = new ArrayDeque<>();

        long gA = nat.start(800.0);
        s.start(true, gA);
        long postA = s.afterHandOver(nat.active);
        s.onVsync(postA, 500_000_000L, 516_666_667L, nat.active, false);
        DriveScheduler.Pending pA = s.takePending(); // GL paused BEFORE calling Native.drawDrive(pA.gen, 500.0)

        // App thread starts Handover B (until = 250ms) before GL enters JNI.
        long gB = nat.start(250.0);
        s.start(true, gB);
        long postB = s.afterHandOver(nat.active);
        if (postB > 0L) postedVsyncs.addLast(postB);

        // GL thread resumes with stale pA: native must reject (-1), leaving B active and telemetry unpolluted.
        int staleRes = nat.drawDrive(pA.gen, pA.vsyncNs / 1e6);
        if (staleRes == 1) telemetry.noteDrivenAt(pA.vsyncNs / 1e6);

        int drawnB = 0;
        boolean appWoken = false;
        long tNs = 216_666_667L;
        for (int step = 0; step < 10 && !postedVsyncs.isEmpty(); step++) {
            long cb = postedVsyncs.removeFirst();
            int act = s.onVsync(cb, tNs, tNs + 16_666_667L, nat.active, false);
            if (act == 1) {
                DriveScheduler.Pending p = s.takePending();
                if (p != null) {
                    double atMs = p.vsyncNs / 1e6;
                    int res = nat.drawDrive(p.gen, atMs);
                    if (res == 1) {
                        telemetry.noteDrivenAt(atMs);
                        drawnB++;
                        long next = s.afterDriveDrawn(p.gen, nat.active, false);
                        if (next > 0L) postedVsyncs.addLast(next);
                    } else if (res == 0) {
                        appWoken = true;
                    }
                }
            }
            tNs += 16_666_667L;
        }
        FramePacer.Begun wakeFrame = telemetry.begin(new long[] {250_000_000L, 266_666_667L}, 250_000_000L, true, 0L, 16_666_667L, null);

        check("delayed drawDrive(A, 500ms) after handover B starts is dropped (-1) and B completes at its own clock",
                pA != null && staleRes == -1 && drawnB == 2 && appWoken
                        && !nat.drawnAt.contains(500.0) && wakeFrame.now == 250.0,
                "staleRes=" + staleRes + " drawnB=" + drawnB + " woken=" + appWoken
                        + " drawnAt=" + nat.drawnAt + " wakeNow=" + wakeFrame.now);
    }

    /**
     * Case 5: A's drawDrive returns 0 (ended), GL pauses after JNI before calling wantFrame().
     * (a) Independent wakeup runs an app frame and hands over B -> A's shouldWakeAppOnEnd(A) returns false
     *     (no extra wantFrame, B continues drawing to completion and wakes app once at B's end).
     * (b) Control without independent wakeup -> A's shouldWakeAppOnEnd(A) returns true and wakes app normally.
     */
    private static void staleEndWakeSuppressedWhenSupersededCase() {
        // (a) Superseded by independent app frame + handover B
        DriveScheduler s = new DriveScheduler();
        FakeNativeDrive nat = new FakeNativeDrive();
        Deque<Long> postedVsyncs = new ArrayDeque<>();
        int wantFrameCalls = 0;

        long gA = nat.start(100.0);
        s.start(true, gA);
        long postA = s.afterHandOver(nat.active);
        s.onVsync(postA, 120_000_000L, 136_666_667L, nat.active, false);
        DriveScheduler.Pending pA = s.takePending();
        int resA = nat.drawDrive(pA.gen, pA.vsyncNs / 1e6); // returns 0 (A ended)

        // GL calls requestEndWake(A) and posts consumeEndWake(A) to app thread; before that runnable executes,
        // an independent wakeup runs frameOnApp() (calling s.stop()) and hands over B.
        boolean queuedWakeA = (resA == 0) && s.requestEndWake(pA.gen);
        s.stop();
        long gB = nat.start(200.0);
        s.start(true, gB);
        long postB = s.afterHandOver(nat.active);
        if (postB > 0L) postedVsyncs.addLast(postB);

        // App thread now drains A's queued consumeEndWake(A): must return false (no extra wantFrame, B untouched).
        if (queuedWakeA && s.consumeEndWake(pA.gen)) wantFrameCalls++;
        int wakeAfterA = wantFrameCalls;

        // B runs to completion and wakes app once at its own end.
        int drawnB = 0;
        long tNs = 166_666_667L;
        for (int step = 0; step < 10 && !postedVsyncs.isEmpty(); step++) {
            long cb = postedVsyncs.removeFirst();
            int act = s.onVsync(cb, tNs, tNs + 16_666_667L, nat.active, false);
            if (act == 1) {
                DriveScheduler.Pending p = s.takePending();
                if (p != null) {
                    int res = nat.drawDrive(p.gen, p.vsyncNs / 1e6);
                    if (res == 1) {
                        drawnB++;
                        long next = s.afterDriveDrawn(p.gen, nat.active, false);
                        if (next > 0L) postedVsyncs.addLast(next);
                    } else if (res == 0 && s.requestEndWake(p.gen) && s.consumeEndWake(p.gen)) {
                        wantFrameCalls++;
                    }
                }
            }
            tNs += 16_666_667L;
        }

        // (b) Control: no independent wakeup during A's end -> requestEndWake + consumeEndWake wakes app once.
        DriveScheduler s2 = new DriveScheduler();
        FakeNativeDrive nat2 = new FakeNativeDrive();
        long gC = nat2.start(100.0);
        s2.start(true, gC);
        long postC = s2.afterHandOver(nat2.active);
        s2.onVsync(postC, 120_000_000L, 136_666_667L, nat2.active, false);
        DriveScheduler.Pending pC = s2.takePending();
        int resC = nat2.drawDrive(pC.gen, pC.vsyncNs / 1e6);
        boolean controlWoke = (resC == 0) && s2.requestEndWake(pC.gen) && s2.consumeEndWake(pC.gen);
        boolean controlNoDoubleWake = !s2.consumeEndWake(pC.gen);

        check("superseded end wake of A does not wake app or kill B; normal end still wakes once",
                resA == 0 && queuedWakeA && wakeAfterA == 0 && drawnB == 2 && wantFrameCalls == 1
                        && controlWoke && controlNoDoubleWake,
                "resA=" + resA + " wakeAfterA=" + wakeAfterA + " drawnB=" + drawnB + " wakes=" + wantFrameCalls
                        + " controlWoke=" + controlWoke + " noDouble=" + controlNoDoubleWake);
    }

    public static void main(String[] args) {
        coalescedHandOverReSchedulesCase();
        staleGenerationCannotStallNewHandOverCase();
        staleStopPausedBeforeJniCannotKillNewHandOverCase();
        staleDrawPausedBeforeJniCannotDrawNewHandOverWithOldTimeCase();
        staleEndWakeSuppressedWhenSupersededCase();
        if (failures > 0) {
            System.out.println(failures + " failed");
            System.exit(1);
        }
        System.out.println("DriveSchedulerTest: all passed");
    }
}
