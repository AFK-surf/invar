package dev.invar;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;

/**
 * Pure-JDK deterministic unit tests for {@link GrabState}, covering:
 * - normal grab + takeStill reset
 * - fail-open null bytes
 * - case 23 cancel + late completion suppression
 * - exact main-thread interleaving (gen1 encodes -> cancel -> gen3 starts -> gen1 late commit ignored -> gen3 commits)
 * - destroy/close suppression of late completions
 * - cancel no-op outside grabbing state (matching Apple case 23 contract)
 */
public final class GrabStateTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("GrabStateTest failed: " + msg);
    }

    public static void main(String[] args) {
        // 1. Normal grab -> commit -> takeStill resets state to 0 and clears bytes.
        {
            GrabState gs = new GrabState();
            check(gs.state() == 0, "initial state 0");
            int g1 = gs.begin();
            check(gs.state() == 1 && gs.isCurrent(g1), "grabbing state 1");
            byte[] png = new byte[] {1, 2, 3, 4};
            check(gs.commit(g1, png) == 1, "commit returns 1");
            check(gs.state() == 2, "state becomes 2");
            byte[] taken = gs.takeStill();
            check(Arrays.equals(taken, png), "takeStill returns bytes");
            check(gs.state() == 0, "takeStill resets state to 0");
            check(gs.takeStill().length == 0, "second takeStill is empty");
        }

        // 2. Fail-open (null bytes) publishes -1 and empty still.
        {
            GrabState gs = new GrabState();
            int g1 = gs.begin();
            check(gs.commit(g1, null) == -1, "null commit returns -1");
            check(gs.state() == -1, "state becomes -1");
            check(gs.takeStill().length == 0, "still remains empty on failure");
            // cancel() when state != 1 is a no-op (matches Apple `if (stillState == 1)`).
            gs.cancel();
            check(gs.state() == -1, "cancel is no-op when state == -1");
        }

        // 3. Exact Opus P1 interleaving via deterministic queued main-thread runnable list:
        //    worker gen1 finishes encoding -> main thread runs cancel (case 23) + immediate retry gen3
        //    -> gen1's queued main-thread commit runs and MUST NOT overwrite gen3 or emit OUTSIDE_GRAB
        //    -> gen3's commit succeeds with gen3's bytes.
        {
            GrabState gs = new GrabState();
            List<Runnable> mainQueue = new ArrayList<>();
            List<Integer> notifications = new ArrayList<>();

            int g1 = gs.begin();
            byte[] staleFrame = new byte[] {9, 9, 9};
            // Worker for g1 finished encoding while g1 was still current and posted commit to main.
            check(gs.isCurrent(g1), "g1 current when worker finishes");
            mainQueue.add(() -> {
                int r = gs.commit(g1, staleFrame);
                if (r != 0) notifications.add(r);
            });

            // Before mainQueue drains g1's commit, main thread cancels g1 (case 23) and starts g3.
            gs.cancel();
            check(gs.state() == 0, "cancel resets state to 0");
            check(!gs.isCurrent(g1), "g1 no longer current after cancel");
            int g3 = gs.begin();
            check(g3 > g1 && gs.state() == 1 && gs.isCurrent(g3), "g3 active");

            // Drain g1's stale main-thread commit: must be completely ignored.
            for (Runnable r : mainQueue) r.run();
            mainQueue.clear();
            check(notifications.isEmpty(), "stale g1 commit must NOT emit OUTSIDE_GRAB");
            check(gs.state() == 1, "g3 must remain in grabbing state 1");
            check(gs.takeStill().length == 0, "g3 still must remain empty");

            // Now g3 finishes and commits on main.
            byte[] freshFrame = new byte[] {42, 43};
            int r3 = gs.commit(g3, freshFrame);
            if (r3 != 0) notifications.add(r3);
            check(notifications.size() == 1 && notifications.get(0) == 1, "only g3 emits OUTSIDE_GRAB(1)");
            check(gs.state() == 2, "state becomes 2 for g3");
            check(Arrays.equals(gs.takeStill(), freshFrame), "fresh g3 frame delivered intact");
        }

        // 4. close()/destroy() invalidates in-flight grab and suppresses late commits (both ok and fail).
        {
            GrabState gs = new GrabState();
            int g1 = gs.begin();
            gs.close();
            check(!gs.isCurrent(g1), "closed grab is not current");
            check(gs.commit(g1, new byte[] {7}) == 0, "closed view ignores late ok commit");
            check(gs.commit(g1, null) == 0, "closed view ignores late fail commit");
        }

        // 5. cancel() when state == 2 does not discard a ready frame or bump state.
        {
            GrabState gs = new GrabState();
            int g1 = gs.begin();
            check(gs.commit(g1, new byte[] {5}) == 1, "ready");
            gs.cancel();
            check(gs.state() == 2, "cancel is no-op when state == 2");
            check(gs.takeStill().length == 1, "ready frame preserved");
        }

        System.out.println("ok   GrabState: normal, fail-open, cancel/retry main-thread interleaving, and close suppression");
    }
}
