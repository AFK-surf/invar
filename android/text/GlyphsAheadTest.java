package dev.invar;

import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.FutureTask;
import java.util.concurrent.TimeUnit;

/**
 * Deterministic unit tests for {@link GlyphsAhead} (no Android dependencies, no sleeps).
 * Run via {@code scripts/check-android-host.sh}.
 */
public final class GlyphsAheadTest {
    private static int failed;

    private static void check(boolean ok, String what) {
        if (ok) return;
        failed++;
        StackTraceElement at = new Throwable().getStackTrace()[1];
        System.err.println("GlyphsAheadTest.java:" + at.getLineNumber() + ": failed: " + what);
    }

    static final class FakeDrawn {
        final String tag;
        boolean released;

        FakeDrawn(String tag) {
            this.tag = tag;
        }

        void release() {
            released = true;
        }
    }

    static final class TestSlot extends GlyphsAhead.Slot<FakeDrawn> {
        final int id;

        TestSlot(int id) {
            this.id = id;
        }
    }

    private static int key(int idx, int sub) {
        return idx | (sub << 26);
    }

    private static GlyphsAhead.Claim<TestSlot> claim(GlyphsAhead<TestSlot, FakeDrawn> ga) {
        synchronized (ga.lock) {
            return ga.claimNext();
        }
    }

    /** 1. Eviction / consumption re-enqueue: subsQueued already set does not suppress re-warming. */
    static void evictionReenqueue() {
        GlyphsAhead<TestSlot, FakeDrawn> ga = new GlyphsAhead<>(FakeDrawn::release, 16);
        List<TestSlot> entries = new ArrayList<>();
        entries.add(new TestSlot(0));
        TestSlot e = entries.get(0);

        // First warm phase 0 and consume it.
        check(ga.ahead(entries, new int[] {key(0, 0)}, 1, 2f, 1, 0), "initial enqueue");
        GlyphsAhead.Claim<TestSlot> c1 = claim(ga);
        check(c1 != null && c1.bit == 1, "claimed phase 0");
        FakeDrawn d1 = new FakeDrawn("p0-first");
        ga.finish(c1, d1);
        check(ga.takeDrawn(e, 0, 2f, 1) == d1, "took first phase 0");
        check(ga.aheadCount == 0 && (e.subsQueued & 1) != 0, "idle with subsQueued bit 0 still set");

        // Re-request phase 0 after eviction/consumption: must re-enqueue and produce result.
        check(ga.ahead(entries, new int[] {key(0, 0)}, 1, 2f, 1, 0), "re-enqueue phase 0 despite subsQueued");
        check(ga.aheadCount == 1, "aheadCount=1 after re-enqueue");
        GlyphsAhead.Claim<TestSlot> c2 = claim(ga);
        check(c2 != null && c2.bit == 1, "re-claimed phase 0");
        FakeDrawn d2 = new FakeDrawn("p0-second");
        ga.finish(c2, d2);
        check(ga.takeDrawn(e, 0, 2f, 1) == d2, "took second phase 0");
        check(ga.aheadCount == 0, "aheadCount=0 after consuming re-enqueued phase 0");
    }

    /** 2. Second distinct phase triggers moved expansion of remaining phases into askedRest. */
    static void movedExpandsRemainingPhases() {
        GlyphsAhead<TestSlot, FakeDrawn> ga = new GlyphsAhead<>(FakeDrawn::release, 16);
        List<TestSlot> entries = new ArrayList<>();
        entries.add(new TestSlot(0));
        TestSlot e = entries.get(0);

        check(ga.ahead(entries, new int[] {key(0, 0)}, 1, 2f, 1, 0), "phase 0 queued");
        GlyphsAhead.Claim<TestSlot> c0 = claim(ga);
        ga.finish(c0, new FakeDrawn("p0"));
        check(claim(ga) == null, "only phase 0 queued initially");

        // Ask phase 1 -> moved=true -> wants phases 1, 2, 3 (phase 1 first, 2 and 3 in rest).
        check(ga.ahead(entries, new int[] {key(0, 1)}, 1, 2f, 1, 0), "phase 1 triggers moved expansion");
        GlyphsAhead.Claim<TestSlot> c1 = claim(ga);
        check(c1 != null && c1.bit == (1 << 1), "phase 1 claimed first");
        ga.finish(c1, new FakeDrawn("p1"));
        GlyphsAhead.Claim<TestSlot> c2 = claim(ga);
        GlyphsAhead.Claim<TestSlot> c3 = claim(ga);
        check(c2 != null && c2.bit == (1 << 2) && c3 != null && c3.bit == (1 << 3), "phases 2 & 3 claimed next");
        ga.finish(c2, new FakeDrawn("p2"));
        ga.finish(c3, new FakeDrawn("p3"));
        check(claim(ga) == null, "all 4 phases done");
        for (int s = 0; s < 4; s++) {
            check(ga.takeDrawn(e, s, 2f, 1) != null, "phase " + s + " available");
        }
        check(ga.aheadCount == 0, "aheadCount=0 after taking all 4");
    }

    /** 3. Skip race Order 1 (re-request before finish -> unskip & reuse) and Order 2 (after finish -> add & redraw). */
    static void skipRaceBothOrders() {
        GlyphsAhead<TestSlot, FakeDrawn> ga = new GlyphsAhead<>(FakeDrawn::release, 16);
        List<TestSlot> entries = new ArrayList<>();
        entries.add(new TestSlot(0));
        TestSlot e = entries.get(0);

        // Order 1: in-flight -> foreground takeDrawn marks skip -> re-request BEFORE finish clears skip -> result kept.
        ga.ahead(entries, new int[] {key(0, 0)}, 1, 2f, 1, 0);
        GlyphsAhead.Claim<TestSlot> c1 = claim(ga);
        check(ga.takeDrawn(e, 0, 2f, 1) == null && (e.skip & 1) != 0, "takeDrawn marks in-flight phase skipped");
        ga.ahead(entries, new int[] {key(0, 0)}, 1, 2f, 1, 0);
        check((e.skip & 1) == 0, "re-request before finish clears skip");
        FakeDrawn d1 = new FakeDrawn("reused");
        ga.finish(c1, d1);
        check(!d1.released && ga.takeDrawn(e, 0, 2f, 1) == d1, "Order 1: unskipped result reused");
        check(ga.aheadCount == 0, "Order 1: aheadCount=0");

        // Order 2: in-flight -> foreground takeDrawn marks skip -> finish releases -> re-request AFTER finish redraws.
        ga.ahead(entries, new int[] {key(0, 0)}, 1, 2f, 1, 0);
        GlyphsAhead.Claim<TestSlot> c2 = claim(ga);
        check(ga.takeDrawn(e, 0, 2f, 1) == null && (e.skip & 1) != 0, "Order 2: skip marked");
        FakeDrawn d2 = new FakeDrawn("discarded");
        ga.finish(c2, d2);
        check(d2.released && ga.aheadCount == 0, "Order 2: skipped result released and count=0");
        check(ga.ahead(entries, new int[] {key(0, 0)}, 1, 2f, 1, 0), "Order 2: re-request after finish queues redraw");
        GlyphsAhead.Claim<TestSlot> c3 = claim(ga);
        check(c3 != null && c3.bit == 1, "Order 2: re-claimed");
        FakeDrawn d3 = new FakeDrawn("redrawn");
        ga.finish(c3, d3);
        check(!d3.released && ga.takeDrawn(e, 0, 2f, 1) == d3, "Order 2: redrawn result taken");
        check(ga.aheadCount == 0, "Order 2: aheadCount=0");
    }

    /** 4. After generation reset, same-scale in-flight entry backfills subsQueued so a subsequent new phase expands. */
    static void resetBackfillsSubsQueuedForInFlight() {
        GlyphsAhead<TestSlot, FakeDrawn> ga = new GlyphsAhead<>(FakeDrawn::release, 16);
        List<TestSlot> entries = new ArrayList<>();
        entries.add(new TestSlot(0));
        TestSlot e = entries.get(0);

        // Gen 0: phase 0 in flight.
        ga.ahead(entries, new int[] {key(0, 0)}, 1, 2f, 1, 0);
        GlyphsAhead.Claim<TestSlot> c0 = claim(ga);
        check(c0 != null && c0.bit == 1, "gen 0 phase 0 in flight");

        // Gen 1 (reset() bumped generation, same scale/faces): re-request phase 0 while still in flight.
        ga.ahead(entries, new int[] {key(0, 0)}, 1, 2f, 1, 1);
        check((e.subsQueued & 1) != 0, "subsQueued backfilled with phase 0 on gen 1");

        // Still gen 1: request phase 1 -> must see subsQueued != 0 -> moved=true -> expand phases 1, 2, 3!
        check(ga.ahead(entries, new int[] {key(0, 1)}, 1, 2f, 1, 1), "phase 1 queued in gen 1");
        check(e.want == ((1 << 1) | (1 << 2) | (1 << 3)), "phases 1..3 expanded: want=" + e.want);

        ga.finish(c0, new FakeDrawn("p0"));
        GlyphsAhead.Claim<TestSlot> c1 = claim(ga);
        GlyphsAhead.Claim<TestSlot> c2 = claim(ga);
        GlyphsAhead.Claim<TestSlot> c3 = claim(ga);
        check(c1 != null && c2 != null && c3 != null && claim(ga) == null, "phases 1..3 all claimed");
        ga.finish(c1, new FakeDrawn("p1"));
        ga.finish(c2, new FakeDrawn("p2"));
        ga.finish(c3, new FakeDrawn("p3"));
        for (int s = 0; s < 4; s++) check(ga.takeDrawn(e, s, 2f, 1) != null, "phase " + s + " taken");
        check(ga.aheadCount == 0, "aheadCount=0");
    }

    /** 5. Full stale deferred handoff suite: merge+cancel, A->B->A, A->B->C, all-cancelled, OOM null finish. */
    static void staleDeferredHandoffSuite() {
        // 5a: A in-flight + B0 + B1 (expands B0..B3) + foreground cancels B0, B2, B3 -> A finish dispatches only B1.
        {
            GlyphsAhead<TestSlot, FakeDrawn> ga = new GlyphsAhead<>(FakeDrawn::release, 16);
            List<TestSlot> entries = new ArrayList<>();
            entries.add(new TestSlot(0));
            TestSlot e = entries.get(0);

            ga.ahead(entries, new int[] {key(0, 0)}, 1, 1f, 1, 0);
            GlyphsAhead.Claim<TestSlot> cA = claim(ga);
            check(ga.aheadCount == 1, "5a: count=1 while A in-flight");

            // Scale changes to 2f: request B0, then B1 (same batch/scale merges pendingWant -> B0..B3).
            ga.ahead(entries, new int[] {key(0, 0), key(0, 1)}, 2, 2f, 1, 1);
            check(ga.aheadCount == 1, "5a: count still 1 with pending B");
            check((e.pendingWant & 0x0F) == 0x0F, "5a: B0+B1 triggered moved expansion into pendingWant");
            // Foreground explicitly consumes B0, B2, and B3, leaving only B1 pending.
            check(ga.takeDrawn(e, 0, 2f, 1) == null, "5a: takeDrawn B0 cancels pending B0");
            check(ga.takeDrawn(e, 2, 2f, 1) == null, "5a: takeDrawn B2 cancels pending B2");
            check(ga.takeDrawn(e, 3, 2f, 1) == null, "5a: takeDrawn B3 cancels pending B3");
            check(e.pendingWant == (1 << 1) && e.pendingFirst == (1 << 1), "5a: only B1 left after B0/B2/B3 cancelled");

            FakeDrawn dA = new FakeDrawn("A");
            boolean handed = ga.finish(cA, dA);
            check(handed && dA.released && ga.aheadCount == 1, "5a: A released, handed off B1, count stays 1");
            GlyphsAhead.Claim<TestSlot> cB1 = claim(ga);
            check(cB1 != null && cB1.bit == (1 << 1) && cB1.scale == 2f && claim(ga) == null, "5a: only B1 claimed");
            FakeDrawn dB1 = new FakeDrawn("B1");
            check(!ga.finish(cB1, dB1) && !dB1.released && ga.aheadCount == 1, "5a: B1 stored, count=1");
            check(ga.takeDrawn(e, 1, 2f, 1) == dB1 && ga.aheadCount == 0, "5a: B1 consumed, count=0");
        }

        // 5a-raw: A in-flight + B0 + B1 (expands B0..B3) + foreground cancels ONLY B0 -> A finish hands off:
        //         B0 is never re-dispatched, B1 is sole first (claimed first), B2 & B3 stay in rest (claimed next).
        {
            GlyphsAhead<TestSlot, FakeDrawn> ga = new GlyphsAhead<>(FakeDrawn::release, 16);
            List<TestSlot> entries = new ArrayList<>();
            entries.add(new TestSlot(0));
            TestSlot e = entries.get(0);

            ga.ahead(entries, new int[] {key(0, 0)}, 1, 1f, 1, 0);
            GlyphsAhead.Claim<TestSlot> cA = claim(ga);
            ga.ahead(entries, new int[] {key(0, 0), key(0, 1)}, 2, 2f, 1, 1);
            check(ga.takeDrawn(e, 0, 2f, 1) == null, "5a-raw: foreground consumes B0 only");
            check(e.pendingWant == ((1 << 1) | (1 << 2) | (1 << 3)) && e.pendingFirst == (1 << 1),
                    "5a-raw: B1 is sole pendingFirst, B2/B3 remain in pendingWant");

            FakeDrawn dA = new FakeDrawn("A-raw");
            check(ga.finish(cA, dA) && dA.released && ga.aheadCount == 1, "5a-raw: handoff preserves count=1");
            check(e.first == (1 << 1) && e.want == ((1 << 1) | (1 << 2) | (1 << 3))
                    && e.inFirst && e.inRest, "5a-raw: B1 in askedFirst, B2/B3 in askedRest");

            GlyphsAhead.Claim<TestSlot> cB1 = claim(ga);
            check(cB1 != null && cB1.bit == (1 << 1) && cB1.scale == 2f, "5a-raw: B1 claimed first");
            GlyphsAhead.Claim<TestSlot> cB2 = claim(ga);
            GlyphsAhead.Claim<TestSlot> cB3 = claim(ga);
            check(cB2 != null && cB2.bit == (1 << 2) && cB3 != null && cB3.bit == (1 << 3) && claim(ga) == null,
                    "5a-raw: B2 and B3 claimed from rest, B0 never dispatched");
            FakeDrawn dB1 = new FakeDrawn("B1-raw");
            FakeDrawn dB2 = new FakeDrawn("B2-raw");
            FakeDrawn dB3 = new FakeDrawn("B3-raw");
            ga.finish(cB1, dB1);
            ga.finish(cB2, dB2);
            ga.finish(cB3, dB3);
            check(ga.takeDrawn(e, 0, 2f, 1) == null, "5a-raw: B0 not present");
            check(ga.takeDrawn(e, 1, 2f, 1) == dB1 && ga.takeDrawn(e, 2, 2f, 1) == dB2
                    && ga.takeDrawn(e, 3, 2f, 1) == dB3 && ga.aheadCount == 0,
                    "5a-raw: B1..B3 consumed and aheadCount=0");
        }

        // 5b: A -> B -> A switch back clears pending B so A finish does NOT overwrite A with B.
        {
            GlyphsAhead<TestSlot, FakeDrawn> ga = new GlyphsAhead<>(FakeDrawn::release, 16);
            List<TestSlot> entries = new ArrayList<>();
            entries.add(new TestSlot(0));
            TestSlot e = entries.get(0);

            ga.ahead(entries, new int[] {key(0, 0)}, 1, 1f, 1, 0);
            GlyphsAhead.Claim<TestSlot> cA = claim(ga);
            ga.ahead(entries, new int[] {key(0, 0)}, 1, 2f, 1, 1); // pending B
            check(e.pendingWant == 1 && e.pendingScale == 2f, "5b: pending B recorded");
            ga.ahead(entries, new int[] {key(0, 0)}, 1, 1f, 1, 2); // switch back to A
            check(e.pendingWant == 0 && (e.skip & 1) == 0, "5b: switch back to A cleared pending B and unskipped A");
            FakeDrawn dA = new FakeDrawn("A-back");
            check(!ga.finish(cA, dA) && !dA.released, "5b: A completed without handoff");
            check(ga.takeDrawn(e, 0, 1f, 1) == dA && ga.aheadCount == 0, "5b: A reused and count=0");
        }

        // 5c: A -> B -> C overwrites pending B with C.
        {
            GlyphsAhead<TestSlot, FakeDrawn> ga = new GlyphsAhead<>(FakeDrawn::release, 16);
            List<TestSlot> entries = new ArrayList<>();
            entries.add(new TestSlot(0));
            TestSlot e = entries.get(0);

            ga.ahead(entries, new int[] {key(0, 0)}, 1, 1f, 1, 0);
            GlyphsAhead.Claim<TestSlot> cA = claim(ga);
            ga.ahead(entries, new int[] {key(0, 0)}, 1, 2f, 1, 1);
            ga.ahead(entries, new int[] {key(0, 2)}, 1, 3f, 2, 2);
            check(e.pendingScale == 3f && e.pendingFaces == 2 && e.pendingWant == (1 << 2), "5c: pending overwritten by C");
            FakeDrawn dA = new FakeDrawn("A");
            check(ga.finish(cA, dA) && dA.released, "5c: A hands off to C");
            GlyphsAhead.Claim<TestSlot> cC = claim(ga);
            check(cC != null && cC.bit == (1 << 2) && cC.scale == 3f && cC.faces == 2, "5c: C claimed");
            FakeDrawn dC = new FakeDrawn("C");
            ga.finish(cC, dC);
            check(ga.takeDrawn(e, 2, 3f, 2) == dC && ga.aheadCount == 0, "5c: C consumed, count=0");
        }

        // 5d: Pending completely cancelled by foreground before A finishes -> A finish decrements aheadCount to 0.
        {
            GlyphsAhead<TestSlot, FakeDrawn> ga = new GlyphsAhead<>(FakeDrawn::release, 16);
            List<TestSlot> entries = new ArrayList<>();
            entries.add(new TestSlot(0));
            TestSlot e = entries.get(0);

            ga.ahead(entries, new int[] {key(0, 0)}, 1, 1f, 1, 0);
            GlyphsAhead.Claim<TestSlot> cA = claim(ga);
            ga.ahead(entries, new int[] {key(0, 0)}, 1, 2f, 1, 1);
            check(ga.takeDrawn(e, 0, 2f, 1) == null && e.pendingWant == 0, "5d: pending fully cancelled");
            FakeDrawn dA = new FakeDrawn("A");
            check(!ga.finish(cA, dA) && dA.released && ga.aheadCount == 0, "5d: count decremented to 0");
        }

        // 5e: A finish(result=null) (OOM) still hands off pending B normally.
        {
            GlyphsAhead<TestSlot, FakeDrawn> ga = new GlyphsAhead<>(FakeDrawn::release, 16);
            List<TestSlot> entries = new ArrayList<>();
            entries.add(new TestSlot(0));
            TestSlot e = entries.get(0);

            ga.ahead(entries, new int[] {key(0, 0)}, 1, 1f, 1, 0);
            GlyphsAhead.Claim<TestSlot> cA = claim(ga);
            ga.ahead(entries, new int[] {key(0, 1)}, 1, 2f, 1, 1);
            check(ga.finish(cA, null) && ga.aheadCount == 1, "5e: OOM null finish still hands off B");
            GlyphsAhead.Claim<TestSlot> cB = claim(ga);
            check(cB != null && cB.bit == (1 << 1) && cB.scale == 2f, "5e: B claimed after null finish");
            FakeDrawn dB = new FakeDrawn("B");
            ga.finish(cB, dB);
            check(ga.takeDrawn(e, 1, 2f, 1) == dB && ga.aheadCount == 0, "5e: B consumed, count=0");
        }
    }

    /** 6. Consecutive keysSweep with detached in-flight entry preserves exact aheadCount (never drifts negative). */
    static void consecutiveSweepsPreserveCount() {
        GlyphsAhead<TestSlot, FakeDrawn> ga = new GlyphsAhead<>(FakeDrawn::release, 16);
        List<TestSlot> entries = new ArrayList<>();
        entries.add(new TestSlot(0));
        entries.add(new TestSlot(1));

        ga.ahead(entries, new int[] {key(0, 0), key(1, 0)}, 2, 2f, 1, 0);
        GlyphsAhead.Claim<TestSlot> c0 = claim(ga); // entry 0 in flight; entry 1 still queued
        check(ga.aheadCount == 2, "count=2 before sweep 1");

        // Sweep 1: entry 0 stays counted (drawing), entry 1 drops -> aheadCount=1.
        ga.forget(entries);
        entries.clear();
        check(ga.aheadCount == 1, "count=1 after sweep 1");

        // Sweep 2 while detached entry 0 is STILL drawing: must keep count=1 for detached entry 0!
        entries.add(new TestSlot(2));
        ga.ahead(entries, new int[] {key(0, 0)}, 1, 2f, 2, 1);
        check(ga.aheadCount == 2, "count=2 with detached entry 0 + new entry 2");
        ga.forget(entries);
        entries.clear();
        check(ga.aheadCount == 1, "count=1 after sweep 2 (detached entry 0 preserved)");

        // Detached entry 0 worker finally finishes -> released and aheadCount drops cleanly to 0.
        FakeDrawn d0 = new FakeDrawn("detached");
        ga.finish(c0, d0);
        check(d0.released && ga.aheadCount == 0, "detached finish releases and brings count to exact 0");
    }

    /** 7. Two workers concurrently drawing two phases of the same entry share 1 slot until both finish & are taken. */
    static void twoWorkersSameEntryConcurrent() {
        GlyphsAhead<TestSlot, FakeDrawn> ga = new GlyphsAhead<>(FakeDrawn::release, 16);
        List<TestSlot> entries = new ArrayList<>();
        entries.add(new TestSlot(0));
        TestSlot e = entries.get(0);

        ga.ahead(entries, new int[] {key(0, 0), key(0, 1)}, 2, 2f, 1, 0);
        check(ga.aheadCount == 1, "single slot for multi-phase entry");
        GlyphsAhead.Claim<TestSlot> w1 = claim(ga);
        GlyphsAhead.Claim<TestSlot> w2 = claim(ga);
        check(w1 != null && w2 != null && w1.bit != w2.bit, "two workers claimed distinct phases");
        // Drain any remaining phases via takeDrawn so only w1 & w2 keep the entry active.
        ga.takeDrawn(e, 2, 2f, 1);
        ga.takeDrawn(e, 3, 2f, 1);
        check(ga.aheadCount == 1, "still 1 while both workers drawing");

        FakeDrawn d1 = new FakeDrawn("w1");
        FakeDrawn d2 = new FakeDrawn("w2");
        ga.finish(w1, d1);
        check(ga.aheadCount == 1, "still 1 after first worker finishes");
        check(ga.takeDrawn(e, Integer.numberOfTrailingZeros(w1.bit), 2f, 1) == d1, "took w1 result");
        check(ga.aheadCount == 1, "still 1 while second worker drawing");
        ga.finish(w2, d2);
        check(ga.aheadCount == 1, "still 1 until w2 result taken");
        check(ga.takeDrawn(e, Integer.numberOfTrailingZeros(w2.bit), 2f, 1) == d2, "took w2 result");
        check(ga.aheadCount == 0, "count=0 once both finished and taken");
    }

    /** 8. Full capacity: later already-asked items still unskip/promote, and later stale (drawing==0) frees own slot. */
    static void fullCapacityDoesNotSkipAskedOrStale() {
        GlyphsAhead<TestSlot, FakeDrawn> ga = new GlyphsAhead<>(FakeDrawn::release, 2);
        List<TestSlot> entries = new ArrayList<>();
        for (int i = 0; i < 4; i++) entries.add(new TestSlot(i));

        // Fill capacity=2 with entry 0 (in-flight + rest phase 2) and entry 1 (stale at scale 1f, drawing==0).
        ga.ahead(entries, new int[] {key(0, 0), key(0, 1)}, 2, 2f, 1, 0);
        GlyphsAhead.Claim<TestSlot> c0 = claim(ga); // phase 0 of entry 0 in flight; phase 1/2/3 still in want
        check(ga.takeDrawn(entries.get(0), 0, 2f, 1) == null, "mark phase 0 of entry 0 skipped");
        // Entry 1 at scale 1f, queued (drawing==0).
        ga.ahead(entries, new int[] {key(1, 0)}, 1, 1f, 1, 0);
        check(ga.aheadCount == 2, "at full capacity 2 (nothing in drawnAhead to evict)");

        // Batch at scale 2f: [entry 2 (new, cannot fit), entry 0 phase 0 (unskip), entry 0 phase 2 (promote to first),
        //                     entry 1 phase 0 (stale drawing==0 -> frees own slot and enqueues at scale 2f)].
        boolean any = ga.ahead(entries, new int[] {key(2, 0), key(0, 0), key(0, 2), key(1, 0)}, 4, 2f, 1, 1);
        check(any, "batch woke workers");
        check(!ga.asked(entries.get(2)), "entry 2 skipped due to full capacity");
        check((entries.get(0).skip & 1) == 0, "entry 0 phase 0 unskipped despite full capacity");
        check((entries.get(0).first & (1 << 2)) != 0, "entry 0 phase 2 promoted to first despite full capacity");
        check(ga.asked(entries.get(1)) && entries.get(1).askScale == 2f && ga.aheadCount == 2,
                "stale entry 1 freed its own slot and re-enqueued at scale 2f");

        // Clean up
        FakeDrawn d0 = new FakeDrawn("e0p0");
        ga.finish(c0, d0);
        check(!d0.released && ga.takeDrawn(entries.get(0), 0, 2f, 1) == d0, "unskipped e0p0 preserved");
    }

    /** 9. Per-slot slotGen change (same scale, same faces) invalidates drawn results and triggers deferred handoff. */
    static void slotGenInvalidationAndDeferredHandoff() {
        final int[] slotGen = {1};
        GlyphsAhead<TestSlot, FakeDrawn> ga = new GlyphsAhead<>(FakeDrawn::release, 16, s -> slotGen[0]);
        List<TestSlot> entries = new ArrayList<>();
        entries.add(new TestSlot(0));
        TestSlot e = entries.get(0);

        // (a) Drawn result at slotGen=1 is stale when taken at slotGen=2 (same scale, same faces): released, count=0.
        check(ga.ahead(entries, new int[] {key(0, 0)}, 1, 2f, 1, 0), "slotGen=1 enqueued");
        GlyphsAhead.Claim<TestSlot> c1 = claim(ga);
        check(c1 != null && c1.slotGen == 1, "claimed with slotGen=1");
        FakeDrawn d1 = new FakeDrawn("sg1");
        ga.finish(c1, d1);
        slotGen[0] = 2;
        check(ga.takeDrawn(e, 0, 2f, 1, 2) == null, "takeDrawn at slotGen=2 rejects slotGen=1 result");
        check(d1.released && ga.aheadCount == 0, "stale slotGen=1 result released and aheadCount=0");

        // (b) In-flight worker at slotGen=2 -> slotGen bumps to 3 -> deferred handoff releases old, dispatches slotGen=3.
        check(ga.ahead(entries, new int[] {key(0, 0)}, 1, 2f, 1, 0), "slotGen=2 enqueued");
        GlyphsAhead.Claim<TestSlot> c2 = claim(ga);
        check(c2 != null && c2.slotGen == 2 && ga.aheadCount == 1, "claimed with slotGen=2");
        slotGen[0] = 3;
        ga.ahead(entries, new int[] {key(0, 0)}, 1, 2f, 1, 0);
        check(e.pendingSlotGen == 3 && e.pendingWant == 1 && ga.aheadCount == 1, "deferred handoff queued for slotGen=3");
        FakeDrawn d2 = new FakeDrawn("sg2-stale");
        check(ga.finish(c2, d2) && d2.released && ga.aheadCount == 1, "old slotGen=2 released and handed off");
        GlyphsAhead.Claim<TestSlot> c3 = claim(ga);
        check(c3 != null && c3.slotGen == 3 && c3.bit == 1, "re-claimed with slotGen=3");
        FakeDrawn d3 = new FakeDrawn("sg3-fresh");
        check(!ga.finish(c3, d3) && !d3.released, "slotGen=3 stored");
        check(ga.takeDrawn(e, 0, 2f, 1, 3) == d3 && ga.aheadCount == 0, "slotGen=3 consumed and aheadCount=0");

        // (c) Warm all 4 phases at slotGen=3, consume all -> bump to slotGen=4 (same scale/faces/gen):
        //     phase 0 resets subsQueued (does NOT expand 1..3), then phase 1 triggers moved expansion of 1..3.
        check(ga.ahead(entries, new int[] {key(0, 1)}, 1, 2f, 1, 0), "slotGen=3 phase 1 triggers expansion 1..3");
        for (int s = 1; s < 4; s++) {
            GlyphsAhead.Claim<TestSlot> c = claim(ga);
            check(c != null && c.slotGen == 3, "slotGen=3 phase " + s + " claimed");
            ga.finish(c, new FakeDrawn("sg3-p" + s));
            check(ga.takeDrawn(e, Integer.numberOfTrailingZeros(c.bit), 2f, 1, 3) != null, "slotGen=3 phase taken");
        }
        check(e.subsQueued == GlyphsAhead.SUB_ALL && ga.aheadCount == 0, "all 4 phases warmed & consumed at slotGen=3");

        slotGen[0] = 4;
        check(ga.ahead(entries, new int[] {key(0, 0)}, 1, 2f, 1, 0), "slotGen=4 phase 0 enqueued");
        check(e.queuedSlotGen == 4 && e.subsQueued == 1 && e.want == 1,
                "slotGen=4 phase 0 resets subsQueued and does not expand 1..3");
        GlyphsAhead.Claim<TestSlot> c40 = claim(ga);
        check(c40 != null && c40.slotGen == 4 && c40.bit == 1, "slotGen=4 phase 0 claimed");
        ga.finish(c40, new FakeDrawn("sg4-p0"));

        check(ga.ahead(entries, new int[] {key(0, 1)}, 1, 2f, 1, 0), "slotGen=4 phase 1 enqueued");
        check(e.want == ((1 << 1) | (1 << 2) | (1 << 3)), "slotGen=4 phase 1 triggers moved expansion of 1..3");
        for (int s = 1; s < 4; s++) {
            GlyphsAhead.Claim<TestSlot> c = claim(ga);
            check(c != null && c.slotGen == 4, "slotGen=4 phase " + s + " claimed");
            ga.finish(c, new FakeDrawn("sg4-p" + s));
        }
        for (int s = 0; s < 4; s++) {
            check(ga.takeDrawn(e, s, 2f, 1, 4) != null, "slotGen=4 phase " + s + " taken");
        }
        check(ga.aheadCount == 0, "slotGen=4 all 4 phases consumed, aheadCount=0");
    }

    /** Wait as the real worker does. The resume action acquires the same lock, so it cannot race ahead of wait(). */
    private static void verifyWake(GlyphsAhead<TestSlot, FakeDrawn> ga, Runnable resume, TestSlot expected, int bit)
            throws Exception {
        CountDownLatch waiting = new CountDownLatch(1);
        FutureTask<GlyphsAhead.Claim<TestSlot>> next = new FutureTask<>(() -> {
            synchronized (ga.lock) {
                GlyphsAhead.Claim<TestSlot> c;
                while ((c = ga.claimNext()) == null) {
                    waiting.countDown();
                    ga.lock.wait();
                }
                return c;
            }
        });
        Thread worker = new Thread(next, "glyphs-ahead-test-worker");
        worker.setDaemon(true);
        worker.start();
        try {
            check(waiting.await(2, TimeUnit.SECONDS), "worker entered wait");
            resume.run();
            GlyphsAhead.Claim<TestSlot> c = next.get(2, TimeUnit.SECONDS);
            check(c.slot == expected && c.bit == bit, "worker resumed on entry " + expected.id + " bit " + bit);
            ga.finish(c, new FakeDrawn("resumed"));
        } finally {
            next.cancel(true);
        }
    }

    /** 10. A paint miss pauses both queues until flush, including requests added during paint. */
    static void activePaintPauseAndDeferredFlush() throws Exception {
        check(GlyphsAhead.WORKER_COUNT == 1, "one raster worker");
        GlyphsAhead<TestSlot, FakeDrawn> ga = new GlyphsAhead<>(FakeDrawn::release, 64);
        List<TestSlot> entries = new ArrayList<>();
        for (int i = 0; i < 25; i++) entries.add(new TestSlot(i));

        ga.ahead(entries, new int[] {key(0, 0), key(1, 0)}, 2, 2f, 1, 0);
        check(ga.takeDrawn(entries.get(0), 0, 2f, 1) == null && ga.inPaint, "foreground miss pauses first phases");
        check(claim(ga) == null, "first phases paused");
        check(ga.ahead(entries, new int[] {key(2, 0)}, 1, 2f, 1, 0), "new request queued during paint");
        check(claim(ga) == null, "new work stays paused");
        verifyWake(ga, () -> check(ga.flushPending(null, 2f, 1, 0), "flush wakes first phases"), entries.get(1), 1);
        check(!ga.inPaint, "flush cleared paint pause");
        GlyphsAhead.Claim<TestSlot> added = claim(ga);
        check(added != null && added.slot == entries.get(2) && added.bit == 1, "new work follows in FIFO order");
        ga.finish(added, new FakeDrawn("added"));

        // Keep both queues live for the moved-glyph flush below.
        ga.ahead(entries, new int[] {key(20, 0), key(20, 1)}, 2, 2f, 1, 0);
        ga.takeDrawn(entries.get(20), 0, 2f, 1);
        check(ga.inPaint && claim(ga) == null, "paint pauses first and extra phases together");
        ga.takeDrawn(entries.get(20), 1, 2f, 1);

        // With only extra phases left, a flush must still wake the worker.
        {
            final int[] slotGen = {5};
            GlyphsAhead<TestSlot, FakeDrawn> mt = new GlyphsAhead<>(FakeDrawn::release, 16, s -> slotGen[0]);
            List<TestSlot> ms = new ArrayList<>();
            for (int i = 0; i < 6; i++) ms.add(new TestSlot(i));
            mt.ahead(ms, new int[] {key(0, 0), key(0, 1)}, 2, 2f, 1, 0);
            // Drain first phases 0 & 1 so only askedRest (phases 2 & 3) remains.
            GlyphsAhead.Claim<TestSlot> f0 = claim(mt);
            GlyphsAhead.Claim<TestSlot> f1 = claim(mt);
            mt.finish(f0, new FakeDrawn("f0"));
            mt.finish(f1, new FakeDrawn("f1"));
            // Foreground miss flips inPaint=true while askedRest is non-empty.
            check(mt.takeDrawn(ms.get(1), 0, 2f, 1, 5) == null && mt.inPaint, "mt inPaint=true with paused askedRest");
            check(claim(mt) == null, "mt askedRest paused before flush");

            verifyWake(mt, () -> check(mt.flushPending(null, 2f, 1, 0), "flush wakes rest phases"), ms.get(0), 1 << 2);
            check(!mt.inPaint, "flush cleared paint pause with only rest phases");

            // Verify flushPending rejects stale entries on each of the 4 fields independently: scale, faces, gen, slotGen.
            TestSlot staleScale = ms.get(2);
            staleScale.queuedScale = 1f; staleScale.queuedFaces = 1; staleScale.queuedGen = 0; staleScale.queuedSlotGen = 5; staleScale.subsQueued = 3;
            TestSlot staleFaces = ms.get(3);
            staleFaces.queuedScale = 2f; staleFaces.queuedFaces = 9; staleFaces.queuedGen = 0; staleFaces.queuedSlotGen = 5; staleFaces.subsQueued = 3;
            TestSlot staleGen = ms.get(4);
            staleGen.queuedScale = 2f; staleGen.queuedFaces = 1; staleGen.queuedGen = 99; staleGen.queuedSlotGen = 5; staleGen.subsQueued = 3;
            TestSlot staleSlotGen = ms.get(5);
            staleSlotGen.queuedScale = 2f; staleSlotGen.queuedFaces = 1; staleSlotGen.queuedGen = 0; staleSlotGen.queuedSlotGen = 4; staleSlotGen.subsQueued = 3;
            List<TestSlot> staleList = new ArrayList<>();
            staleList.add(staleScale);
            staleList.add(staleFaces);
            staleList.add(staleGen);
            staleList.add(staleSlotGen);
            check(!mt.flushPending(staleList, 2f, 1, 0), "all 4 stale slots rejected without waking");
            check(!mt.asked(staleScale) && !mt.asked(staleFaces) && !mt.asked(staleGen) && !mt.asked(staleSlotGen),
                    "none of stale scale/faces/gen/slotGen slots enqueued");
        }

        // Record a deferred moved glyph (entry 21 painted at phase 0 then phase 1, leaving phases 2 & 3).
        TestSlot moved = entries.get(21);
        moved.queuedScale = 2f;
        moved.queuedFaces = 1;
        moved.queuedGen = 0;
        moved.queuedSlotGen = 0;
        moved.subsQueued = (1 << 0) | (1 << 1);

        List<TestSlot> pending = new ArrayList<>();
        pending.add(moved);
        pending.add(moved); // duplicate in same frame must be idempotent
        check(ga.flushPending(pending, 2f, 1, 0), "flushPending wakes paused askedRest and enqueues moved rest phases");
        check(!ga.inPaint, "flushPending cleared inPaint");

        // Now workers resume and claim entry 20 phases 2 & 3 + entry 21 phases 2 & 3!
        int restClaims = 0;
        int e20Bits = 0, e21Bits = 0;
        while (true) {
            GlyphsAhead.Claim<TestSlot> c = claim(ga);
            if (c == null) break;
            restClaims++;
            if (c.slot.id == 20) e20Bits |= c.bit;
            if (c.slot.id == 21) e21Bits |= c.bit;
            ga.finish(c, new FakeDrawn("r" + c.slot.id));
        }
        check(restClaims == 4 && e20Bits == ((1 << 2) | (1 << 3)) && e21Bits == ((1 << 2) | (1 << 3)),
                "resumed askedRest + flushed moved phases 2 & 3: count=" + restClaims);

        ga.ahead(entries, new int[] {key(23, 0)}, 1, 2f, 1, 0);
        ga.takeDrawn(entries.get(24), 0, 2f, 1);
        ga.beginShape();
        check(ga.inPaint && ga.inShape, "both pauses set before forget");
        ga.forget(entries);
        check(!ga.inPaint && !ga.inShape, "forget cleared both pauses");
        check(ga.ahead(entries, new int[] {key(23, 0)}, 1, 2f, 1, 1), "queued after forget");
        GlyphsAhead.Claim<TestSlot> fresh = claim(ga);
        check(fresh != null && fresh.slot == entries.get(23), "worker can claim immediately after forget");
    }

    /** 11. A cold measurement must release the worker even if no frame follows. */
    static void shapePauseAndFailOpenResume() throws Exception {
        GlyphsAhead<TestSlot, FakeDrawn> ga = new GlyphsAhead<>(FakeDrawn::release);
        List<TestSlot> entries = new ArrayList<>();
        entries.add(new TestSlot(0));
        entries.add(new TestSlot(1));
        TestSlot e = entries.get(0);

        ga.beginShape();
        check(ga.ahead(entries, new int[] {key(0, 0)}, 1, 2f, 1, 0), "queued during shape");
        check(ga.inShape && claim(ga) == null, "first phase paused during shape");
        verifyWake(ga, () -> {
            try {
                throw new IllegalStateException("measurement failed");
            } catch (IllegalStateException expected) {
                // No paint or frame flush follows this measurement.
            } finally {
                check(ga.endShape(), "measurement cleanup wakes first phase");
            }
        }, e, 1);
        check(!ga.inShape && !ga.endShape(), "endShape is idempotent");

        ga.ahead(entries, new int[] {key(0, 1)}, 1, 2f, 1, 0);
        ga.beginShape();
        check(e.inFirst && e.inRest && claim(ga) == null, "shape pauses both queues");
        ga.takeDrawn(entries.get(1), 0, 2f, 1);
        check(!ga.endShape() && ga.inPaint && claim(ga) == null, "paint outlasts shape");
        verifyWake(ga, () -> check(ga.flushPending(null, 2f, 1, 0), "paint ends last"), e, 1 << 1);

        ga.takeDrawn(entries.get(1), 0, 2f, 1);
        ga.beginShape();
        check(ga.inPaint && !ga.flushPending(null, 2f, 1, 0), "shape outlasts paint");
        check(!ga.inPaint && ga.inShape && claim(ga) == null, "shape alone pauses remaining extra phases");
        verifyWake(ga, () -> check(ga.endShape(), "shape ends last"), e, 1 << 2);
        check(!ga.endShape(), "repeated endShape does not wake even with work queued");
    }

    /** 12. Frame gate blocks endShape/ahead/flushPending/finish wakeups until outermost endFrame, and survives exceptions and forget. */
    static void frameGateBlocksMidFrameWakeAndReleasesOnExit() throws Exception {
        GlyphsAhead<TestSlot, FakeDrawn> ga = new GlyphsAhead<>(FakeDrawn::release, 16);
        List<TestSlot> entries = new ArrayList<>();
        for (int i = 0; i < 4; i++) entries.add(new TestSlot(i));
        TestSlot e0 = entries.get(0);
        TestSlot e1 = entries.get(1);
        TestSlot e2 = entries.get(2);

        // (a) Inside beginFrame(), beginShape/endShape, ahead, and flushPending must NOT wake or allow claims.
        ga.beginFrame();
        check(ga.frameDepth == 1, "frameDepth=1 after beginFrame");
        ga.beginShape();
        check(ga.ahead(entries, new int[] {key(0, 0)}, 1, 2f, 1, 0), "ahead enqueues during frame+shape");
        check(!ga.endShape(), "endShape does not wake while inFrame");
        check(claim(ga) == null, "claimNext stays null after endShape during frame");

        // Second measurement + paint miss + deferred moved-glyph flush inside the same frame.
        ga.beginShape();
        check(!ga.endShape(), "second endShape does not wake while inFrame");
        check(ga.takeDrawn(e1, 0, 2f, 1) == null && ga.inPaint, "paint miss sets inPaint during frame");
        e2.queuedScale = 2f;
        e2.queuedFaces = 1;
        e2.queuedGen = 0;
        e2.queuedSlotGen = 0;
        e2.subsQueued = (1 << 0) | (1 << 1);
        List<TestSlot> pending = new ArrayList<>();
        pending.add(e2);
        check(!ga.flushPending(pending, 2f, 1, 0), "flushPending enqueues moved phases without waking during frame");
        check(!ga.inPaint && ga.frameDepth == 1 && claim(ga) == null, "inPaint cleared but frame gate still blocks claim");

        // End of frame wakes the worker exactly once and hands over queued work.
        verifyWake(ga, () -> check(ga.endFrame(), "endFrame wakes worker when queued work exists"), e0, 1);
        check(ga.frameDepth == 0 && !ga.endFrame(), "endFrame at depth 0 is an idempotent no-op");
        // Drain remaining rest phases from e2.
        GlyphsAhead.Claim<TestSlot> r2 = claim(ga);
        GlyphsAhead.Claim<TestSlot> r3 = claim(ga);
        check(r2 != null && r2.slot == e2 && r3 != null && r3.slot == e2 && claim(ga) == null,
                "moved phases queued by flushPending inside frame are claimed after endFrame");
        ga.finish(r2, new FakeDrawn("e2p2"));
        ga.finish(r3, new FakeDrawn("e2p3"));

        // (b) Empty frame (no queued work) does not wake on endFrame.
        ga.beginFrame();
        check(!ga.endFrame(), "endFrame returns false when no work is queued");

        // (c) Nested beginFrame/endFrame and forget() inside a frame keep the gate armed until outermost endFrame.
        ga.beginFrame();
        ga.beginFrame();
        check(ga.frameDepth == 2, "nested frameDepth=2");
        ga.ahead(entries, new int[] {key(0, 0)}, 1, 2f, 1, 0);
        ga.forget(entries);
        check(ga.frameDepth == 2, "forget preserves active frameDepth");
        ga.ahead(entries, new int[] {key(1, 0)}, 1, 2f, 1, 1);
        check(!ga.endFrame() && ga.frameDepth == 1 && claim(ga) == null, "inner endFrame does not release gate");
        verifyWake(ga, () -> check(ga.endFrame(), "outermost endFrame wakes queued work after forget"), e1, 1);
        check(ga.frameDepth == 0, "frameDepth=0 after nested exit");

        // (d) Deferred handoff in finish() during a frame does not allow claiming until endFrame.
        ga.ahead(entries, new int[] {key(0, 0)}, 1, 1f, 1, 2);
        GlyphsAhead.Claim<TestSlot> inFlight = claim(ga);
        check(inFlight != null, "claimed scale 1f before frame");
        ga.beginFrame();
        ga.ahead(entries, new int[] {key(0, 0)}, 1, 2f, 1, 3);
        check(ga.finish(inFlight, new FakeDrawn("stale")), "stale finish hands off pending during frame");
        check(claim(ga) == null, "handed-off work stays paused while inFrame");
        verifyWake(ga, () -> check(ga.endFrame(), "endFrame wakes handed-off work"), e0, 1);

        // (e) Exception inside try/finally never leaks frameDepth or permanently locks out background warming.
        TestSlot e3 = entries.get(3);
        ga.beginFrame();
        try {
            ga.ahead(entries, new int[] {key(3, 0)}, 1, 2f, 1, 4);
            ga.takeDrawn(e0, 0, 2f, 1);
            throw new IllegalStateException("simulated frame failure");
        } catch (IllegalStateException expected) {
            // Expected path: finally must clear inPaint and frameDepth.
        } finally {
            check(!ga.flushPending(null, 2f, 1, 4), "finally flushPending clears inPaint while still inFrame");
            check(ga.endFrame(), "finally endFrame releases gate and wakes queued work");
        }
        check(ga.frameDepth == 0 && !ga.inPaint, "no leaked frameDepth or inPaint after exception");
        GlyphsAhead.Claim<TestSlot> afterEx = claim(ga);
        check(afterEx != null && afterEx.slot == e3 && afterEx.bit == 1, "worker claims normally after exception recovery");
        ga.finish(afterEx, new FakeDrawn("recovered"));

        // (f) Standalone beginShape/endShape outside a frame still wakes immediately.
        ga.beginShape();
        ga.ahead(entries, new int[] {key(0, 1)}, 1, 2f, 1, 5);
        check(claim(ga) == null, "standalone shape pauses worker");
        verifyWake(ga, () -> check(ga.endShape(), "standalone endShape wakes immediately outside frame"), e0, 1 << 1);
    }

    private static int waiters(GlyphsAhead<TestSlot, FakeDrawn> ga) throws ReflectiveOperationException {
        java.lang.reflect.Field field = GlyphsAhead.class.getDeclaredField("detachedWaiters");
        field.setAccessible(true);
        synchronized (ga.lock) {
            return field.getInt(ga);
        }
    }

    private static void detachedGate() throws Exception {
        GlyphsAhead<TestSlot, FakeDrawn> ga = new GlyphsAhead<>(FakeDrawn::release);
        check(ga.awaitForegroundIdle(), "idle");
        for (String exit : new String[] {"frame", "flush", "forget", "interrupt"}) {
            List<TestSlot> slots = new ArrayList<>();
            slots.add(new TestSlot(0));
            if (exit.equals("flush") || exit.equals("forget")) {
                ga.ahead(slots, new int[] {0}, 1, 2f, 1, 0);
                ga.takeDrawn(slots.get(0), 0, 2f, 1);
                check(ga.inPaint, "paint miss");
            } else {
                ga.beginFrame();
                ga.beginFrame();
                check(ga.awaitForegroundIdle(), "frame owner can reenter");
                check(!ga.endFrame(), "inner frame");
            }
            // The latch fires while holding the monitor. The test can acquire it only
            // once wait() releases it, or if the gate incorrectly returns early.
            CountDownLatch entered = new CountDownLatch(1);
            boolean interrupt = exit.equals("interrupt");
            FutureTask<Boolean> result = new FutureTask<>(() -> {
                synchronized (ga.lock) {
                    entered.countDown();
                    boolean ok = ga.awaitForegroundIdle();
                    return ok == !interrupt && Thread.currentThread().isInterrupted() == interrupt;
                }
            });
            Thread worker = new Thread(result);
            worker.setDaemon(true);
            worker.start();
            check(entered.await(5, TimeUnit.SECONDS), "entered " + exit);
            check(waiters(ga) == 1, "blocked until " + exit);
            switch (exit) {
                case "frame": check(!ga.endFrame(), "no raster work"); break;
                case "flush": ga.flushPending(null, 2f, 1, 0); break;
                case "forget": ga.forget(slots); break;
                case "interrupt": worker.interrupt(); break;
                default: throw new AssertionError(exit);
            }
            check(result.get(5, TimeUnit.SECONDS), "return and interrupt status after " + exit);
            check(waiters(ga) == 0, "no leaked waiter after " + exit);
            if (interrupt) ga.endFrame();
            check(ga.awaitForegroundIdle(), "idle after " + exit);
        }
    }

    public static void main(String[] args) throws Exception {
        detachedGate();
        evictionReenqueue();
        movedExpandsRemainingPhases();
        skipRaceBothOrders();
        resetBackfillsSubsQueuedForInFlight();
        staleDeferredHandoffSuite();
        consecutiveSweepsPreserveCount();
        twoWorkersSameEntryConcurrent();
        fullCapacityDoesNotSkipAskedOrStale();
        slotGenInvalidationAndDeferredHandoff();
        activePaintPauseAndDeferredFlush();
        shapePauseAndFailOpenResume();
        frameGateBlocksMidFrameWakeAndReleasesOnExit();
        if (failed > 0) {
            System.err.println("GlyphsAheadTest: " + failed + " failed");
            System.exit(1);
        }
        System.out.println("GlyphsAheadTest: ok");
    }
}
