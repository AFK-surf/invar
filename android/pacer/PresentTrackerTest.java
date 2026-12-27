package dev.invar;

import java.util.HashMap;
import java.util.Map;

/**
 * PresentTracker on its own: frames swapped, what the system then says of them (a table of times by frame id, as
 * EGL_ANDROID_get_frame_timestamps would), and what it counts. No clock, no thread, no Android.
 */
public final class PresentTrackerTest {
    private static int failed;

    private static void check(boolean ok, String what) {
        if (ok) return;
        failed++;
        StackTraceElement at = new Throwable().getStackTrace()[1];
        System.err.println("PresentTrackerTest.java:" + at.getLineNumber() + ": failed: " + what);
    }

    private static final long MS = 1_000_000L;
    /** 120 Hz and 60 Hz frames (ns). */
    private static final long P120 = 8_333_333L, P60 = 16_666_667L;

    /** What the system says, by frame id: rendering complete, latch, first composition, display present. */
    static final class Times implements PresentTracker.Times {
        final Map<Long, long[]> said = new HashMap<>();
        int reads;

        void say(long id, long renderingComplete, long present) {
            said.put(id, new long[] {renderingComplete, -2, -2, present});
        }

        @Override public int read(long id, long[] out) {
            reads++;
            long[] v = said.get(id);
            if (v == null) return 0;
            System.arraycopy(v, 0, out, 0, 4);
            return 1;
        }
    }

    private static double[] taken(PresentTracker p) {
        double[] out = new double[PresentTracker.FIELDS];
        p.take(out);
        return out;
    }

    /** A plain 120 Hz interactive frame: drawn from {@code start}, to be shown at {@code shows}. */
    private static void frame(PresentTracker p, long id, long start, long shows, boolean askedNext, boolean following) {
        p.submit(id, start, start + 2 * MS, 2 * MS, shows, P120, 120f, 1, false, false, true, askedNext, following, start + 2 * MS);
    }

    /** Deadline miss: the first frame of a motion lands two refreshes past what it owed. */
    static void deadlineMiss() {
        PresentTracker p = new PresentTracker();
        Times t = new Times();
        long shows = 1000 * MS;
        frame(p, 1, shows - 10 * MS, shows, true, false);
        t.say(1, shows - 6 * MS, shows + 2 * P120);
        check(p.poll(t, shows + 3 * P120), "settled");
        double[] d = taken(p);
        check(d[0] == 1 && d[1] == 1 && d[2] == 2, "one frame, one jank, two beats: " + d[0] + " " + d[1] + " " + d[2]);
        check(d[3] == 1 && d[4] == 1, "active frame and active jank");
        check(Math.abs(d[10] - 2 * P120 / 1e6) < 1e-6, "worst miss two refreshes: " + d[10]);
        check(d[11] == 120, "top rate said");
        check(p.inFlight() == 0, "nothing in flight");
        check(!p.take(new double[PresentTracker.FIELDS]), "taken once");
    }

    /** On time: shown at what it owed, nothing missed. */
    static void onTime() {
        PresentTracker p = new PresentTracker();
        Times t = new Times();
        long shows = 1000 * MS;
        frame(p, 1, shows - 10 * MS, shows, true, false);
        t.say(1, shows - 6 * MS, shows + P120 / 3);
        p.poll(t, shows + P120);
        double[] d = taken(p);
        check(d[0] == 1 && d[1] == 0 && d[2] == 0, "on time, within half a refresh: no jank");
    }

    /** A motion's stale refreshes counted once by the gap, never again by the same frame's deadline. */
    static void gapNotDoubleCounted() {
        PresentTracker p = new PresentTracker();
        Times t = new Times();
        long base = 2000 * MS;
        // frames 1..3 each refresh, frame 4 three refreshes after 3 (two stale), which is also 2 past its own shows
        for (int k = 1; k <= 3; k++) {
            long shows = base + k * P120;
            frame(p, k, shows - 6 * MS, shows, true, k > 1);
            t.say(k, shows - 3 * MS, shows);
        }
        long shows4 = base + 4 * P120;
        frame(p, 4, shows4 - 6 * MS, shows4, true, true);
        t.say(4, shows4 - 3 * MS, base + 6 * P120);
        p.poll(t, base + 7 * P120);
        double[] d = taken(p);
        check(d[0] == 4, "four frames: " + d[0]);
        check(d[1] == 1, "one jank: " + d[1]);
        check(d[2] == 2, "two refreshes missed, not 2 + 2: " + d[2]);
        check(Math.abs(d[10] - 2 * P120 / 1e6) < 1e-3, "worst miss: the gap past one refresh: " + d[10]);
    }

    /** Every frame a refresh past its expected time while the screen changes every refresh: latency, no jank. */
    static void steadyOffsetIsNotJank() {
        PresentTracker p = new PresentTracker();
        Times t = new Times();
        long base = 3000 * MS;
        long shows1 = base + P120;
        frame(p, 1, shows1 - 6 * MS, shows1, true, false);
        t.say(1, shows1 - 3 * MS, shows1);
        for (int k = 2; k <= 10; k++) {
            long shows = base + k * P120;
            frame(p, k, shows - 6 * MS, shows, true, true);
            t.say(k, shows - 3 * MS, shows + P120);
        }
        p.poll(t, base + 20 * P120);
        double[] d = taken(p);
        check(d[0] == 10 && d[1] == 1 && d[2] == 1,
                "only the one refresh the step to the later pipeline left stale: " + d[0] + " " + d[1] + " " + d[2]);
    }

    /** A frame the display never showed (-1): jank, one beat; on a display that never said any frame shown, nothing. */
    static void neverShown() {
        PresentTracker p = new PresentTracker();
        Times t = new Times();
        long base = 4000 * MS;
        frame(p, 1, base, base + P120, true, false);
        t.say(1, base + 3 * MS, PresentTracker.INVALID);
        p.poll(t, base + 10 * P120);
        double[] d = taken(p);
        check(d[0] == 0 && d[1] == 0, "no frame ever shown: -1 says nothing yet");

        frame(p, 2, base + P120, base + 2 * P120, true, true);
        t.say(2, base + P120 + 3 * MS, base + 2 * P120);
        frame(p, 3, base + 2 * P120, base + 3 * P120, true, true);
        t.say(3, base + 2 * P120 + 3 * MS, PresentTracker.INVALID);
        // frame 4 shown two refreshes after 2: the chain broken by 3's drop, so 4 is not blamed for 3's refresh again
        frame(p, 4, base + 3 * P120, base + 4 * P120, true, true);
        t.say(4, base + 3 * P120 + 3 * MS, base + 4 * P120);
        p.poll(t, base + 10 * P120);
        d = taken(p);
        check(d[0] == 3, "three frames: " + d[0]);
        check(d[1] == 1 && d[2] == 1, "the drop once: " + d[1] + " " + d[2]);
        check(d[3] == 3 && d[4] == 1, "active: " + d[3] + " " + d[4]);
    }

    /** Pending (-2): kept while young, let go uncounted after 500 ms, the next not chained to what came before. */
    static void pendingRetired() {
        PresentTracker p = new PresentTracker();
        Times t = new Times();
        long base = 5000 * MS;
        frame(p, 1, base, base + P120, true, false);
        t.say(1, base + 3 * MS, base + P120);
        frame(p, 2, base + P120, base + 2 * P120, true, true);
        t.say(2, PresentTracker.PENDING, PresentTracker.PENDING);
        frame(p, 3, base + 2 * P120, base + 3 * P120, true, true);
        t.say(3, base + 2 * P120 + 3 * MS, base + 3 * P120);
        p.poll(t, base + 100 * MS);
        check(p.inFlight() == 2, "2 pending holds 3 back: " + p.inFlight());
        double[] d = taken(p);
        check(d[0] == 1 && d[1] == 0, "1 settled");
        p.poll(t, base + 2 * MS + 600 * MS);
        check(p.inFlight() == 0, "2 retired after 500 ms, 3 settled");
        d = taken(p);
        // 3, shown at its own time, is not chained to 1 across 2 (a gap of two refreshes): no jank
        check(d[0] == 1 && d[1] == 0, "the retired frame blames nothing: " + d[0] + " " + d[1]);
    }

    /** An id no longer kept by the system (or no EGL): let go uncounted. */
    static void unreadRetired() {
        PresentTracker p = new PresentTracker();
        Times t = new Times();
        frame(p, 7, 0, P120, true, false);
        check(!p.poll(t, 10 * MS), "nothing settled");
        check(p.inFlight() == 0, "let go");
    }

    /** Paced (20 Hz on purpose): no jank however late; its true GPU time leaves the lazy dequeueBuffer's sleep out. */
    static void pacedStripsSleep() {
        PresentTracker p = new PresentTracker();
        Times t = new Times();
        long base = 6000 * MS;
        // drawn from base, its draw ending 50 ms later of which 3 ms CPU (the rest the dequeueBuffer's sleep); the GPU
        // done 2 ms after the draw: 5 ms of real work
        p.submit(1, base, base + 50 * MS, 3 * MS, base + 10 * MS, 50 * MS, 120f, 1, true, true, false, false, false, base + 50 * MS);
        t.say(1, base + 52 * MS, base + 200 * MS);
        p.poll(t, base + 300 * MS);
        double[] d = taken(p);
        check(d[0] == 0 && d[1] == 0 && d[2] == 0, "paced: no present frame, no jank");
        check(d[6] == 1 && d[7] == 0 && d[8] == 0, "one true GPU frame, under 8 ms: " + d[6] + " " + d[7]);
        check(Math.abs(d[9] - 5.0) < 1e-6, "5 ms: " + d[9]);

        // the same not paced: its whole wall to the GPU's completion
        p.submit(2, base, base + 50 * MS, 3 * MS, 0, P120, 120f, 1, false, false, false, false, false, base + 50 * MS);
        t.say(2, base + 52 * MS, base + 60 * MS);
        p.poll(t, base + 300 * MS);
        d = taken(p);
        check(d[6] == 1 && d[7] == 1 && d[8] == 1, "over 8 and 16 ms");
        check(Math.abs(d[9] - 52.0) < 1e-6, "52 ms: " + d[9]);
        check(d[0] == 1 && d[1] == 0, "no shows said, unchained: no deadline to miss");
    }

    /** True GPU time out of bounds (a clock gone back, a minute) not counted. */
    static void gpuBounds() {
        PresentTracker p = new PresentTracker();
        Times t = new Times();
        p.submit(1, 100 * MS, 102 * MS, -1, 0, P120, 120f, 1, false, false, false, false, false, 102 * MS);
        t.say(1, 50 * MS, 110 * MS);
        p.submit(2, 100 * MS, 102 * MS, -1, 0, P120, 120f, 1, false, false, false, false, false, 102 * MS);
        t.say(2, 100 * MS + 61_000 * MS, 110 * MS + P120);
        p.poll(t, 200 * MS);
        double[] d = taken(p);
        check(d[6] == 0, "neither counted: " + d[6]);
    }

    /** True GPU time summed, and that of the frames timed by stage apart: a timed frame's against its neighbours'. */
    static void timedTrueGpu() {
        PresentTracker p = new PresentTracker();
        Times t = new Times();
        long base = 1000 * MS;
        for (int i = 0; i < 4; i++) {
            long start = base + i * P120;
            frame(p, i + 1, start, start + 2 * P120, true, i > 0);
            // (the second frame timed by stage)
            p.timedLast(i == 1);
            // (rendering complete 3 ms after its start, the timed one 5)
            t.say(i + 1, start + (i == 1 ? 5 : 3) * MS, start + 2 * P120);
        }
        p.poll(t, base + 10 * P120);
        double[] d = taken(p);
        check(d[6] == 4, "four frames' GPU time: " + d[6]);
        check(Math.abs(d[12] - 14.0) < 1e-6, "summed 3 + 5 + 3 + 3: " + d[12]);
        check(Math.abs(d[13] - 5.0) < 1e-6 && d[14] == 1, "the timed one apart: " + d[13] + " " + d[14]);
        double[] e = taken(p);
        check(e[12] == 0 && e[13] == 0 && e[14] == 0, "put back to none");
    }

    /** LTPO: an interactive frame at a period longer than 1.25x the top rate's counted active at a low rate. */
    static void activeLowHz() {
        PresentTracker p = new PresentTracker();
        Times t = new Times();
        long base = 7000 * MS;
        p.submit(1, base, base + 2 * MS, 2 * MS, base + P60, P60, 120f, 1, false, false, true, true, false, base + 2 * MS);
        t.say(1, base + 4 * MS, base + P60);
        p.submit(2, base + P60, base + P60 + 2 * MS, 2 * MS, base + P60 + P120, P120, 120f, 1, false, false, true, true, true, base + P60);
        t.say(2, base + P60 + 4 * MS, base + P60 + P120);
        p.submit(3, base + P60 + P120, base + P60 + P120 + 2 * MS, 2 * MS, base + P60 + 2 * P120, P60, 120f, 1, false, false, false, false, true, base);
        t.say(3, base + P60 + P120 + 4 * MS, base + P60 + 2 * P120);
        p.poll(t, base + 100 * MS);
        double[] d = taken(p);
        check(d[3] == 2 && d[5] == 1, "two active, one at 60 Hz on a 120 Hz display: " + d[3] + " " + d[5]);
        check(d[0] == 3 && d[1] == 0, "no jank");
    }

    /** A reset (pause, a surface gone or made): what was in flight let go uncounted, nothing chained across it. */
    static void resetClears() {
        PresentTracker p = new PresentTracker();
        Times t = new Times();
        long base = 8000 * MS;
        frame(p, 1, base, base + P120, true, false);
        t.say(1, base + 3 * MS, base + P120);
        p.poll(t, base + 2 * P120);
        taken(p);
        frame(p, 2, base + P120, base + 2 * P120, true, true);
        t.say(2, base + P120 + 3 * MS, base + 2 * P120 + 40 * P120);
        p.reset();
        check(p.inFlight() == 0, "let go");
        check(!p.poll(t, base + 100 * P120), "nothing settled after the reset");
        // the first frame after: shown on time, 1 s after the last before the reset, not a gap
        long shows = base + 120 * P120;
        frame(p, 3, shows - 5 * MS, shows, true, true);
        t.say(3, shows - 2 * MS, shows);
        p.poll(t, shows + P120);
        double[] d = taken(p);
        check(d[0] == 1 && d[1] == 0, "no jank across the reset: " + d[1]);
    }

    /** Chains: only within a continuity, only where the frame before asked for this one or this one followed it. */
    static void chainRules() {
        PresentTracker p = new PresentTracker();
        Times t = new Times();
        long base = 9000 * MS;
        // a rest: frame 1 asked for nothing, frame 2 (new input) 300 ms later and on time: no jank
        frame(p, 1, base, base + P120, false, false);
        t.say(1, base + 3 * MS, base + P120);
        long s2 = base + 300 * MS;
        frame(p, 2, s2 - 5 * MS, s2, true, false);
        t.say(2, s2 - 2 * MS, s2);
        // another continuity: frame 3 asked for by 2, but after a pause's boundary: not chained (its own shows on time)
        long s3 = s2 + 10 * P120;
        p.submit(3, s3 - 5 * MS, s3 - 3 * MS, 2 * MS, s3, P120, 120f, 2, false, false, true, true, true, s3);
        t.say(3, s3 - 2 * MS, s3);
        // a gap of 2 s or more is a rest, not stale refreshes
        long s4 = s3 + 2_500 * MS;
        p.submit(4, s4 - 5 * MS, s4 - 3 * MS, 2 * MS, s4, P120, 120f, 2, false, false, true, true, true, s4);
        t.say(4, s4 - 2 * MS, s4);
        p.poll(t, s4 + P120);
        double[] d = taken(p);
        check(d[0] == 4 && d[1] == 0, "no jank: " + d[1]);
    }

    /** Sixteen in flight at most: the oldest let go uncounted; the same id twice kept once. */
    static void ringBounds() {
        PresentTracker p = new PresentTracker();
        Times t = new Times();
        for (int k = 0; k < PresentTracker.SLOTS + 1; k++) frame(p, k, k * P120, (k + 1) * P120, true, k > 0);
        check(p.inFlight() == PresentTracker.SLOTS, "sixteen: " + p.inFlight());
        frame(p, PresentTracker.SLOTS, 0, 0, true, true);
        check(p.inFlight() == PresentTracker.SLOTS, "the same id kept once");
        for (int k = 1; k <= PresentTracker.SLOTS; k++) t.say(k, k * P120 + 3 * MS, (k + 1) * P120);
        p.poll(t, 100 * P120);
        double[] d = taken(p);
        check(d[0] == PresentTracker.SLOTS && d[1] == 0, "frame 0 let go, the rest on time: " + d[0] + " " + d[1]);
        // a negative id (the extension missing): nothing kept
        frame(p, -3, 0, 0, true, true);
        check(p.inFlight() == 0, "nothing kept for no id");
    }

    /** A display that never says a frame was shown, nor a GPU time: nothing to tell, however many frames (top rate set). */
    static void silentDeviceTellsNothing() {
        PresentTracker p = new PresentTracker();
        Times t = new Times();
        for (int k = 1; k <= 5; k++) {
            frame(p, k, k * P120, (k + 1) * P120, true, k > 1);
            t.say(k, PresentTracker.INVALID, PresentTracker.INVALID);
        }
        check(!p.poll(t, 100 * P120), "poll: nothing counted");
        check(!p.take(new double[PresentTracker.FIELDS]), "take: nothing to send (no [0..0, 120] delta)");
        check(p.inFlight() == 0, "all settled");
    }

    /** A display that cannot say when it shows a frame, only when the GPU finished it: waited for, no jank told. */
    static void shownNeverSaidTellsGpuAlone() {
        PresentTracker p = new PresentTracker();
        Times t = new Times();
        long base = 10_000 * MS;
        frame(p, 1, base, base + P120, true, false);
        frame(p, 2, base + P120, base + 2 * P120, true, true);
        t.say(1, PresentTracker.PENDING, PresentTracker.INVALID);
        t.say(2, PresentTracker.PENDING, PresentTracker.INVALID);
        check(!p.poll(t, base + 2 * P120) && p.inFlight() == 2, "their GPU work not done: both kept");
        t.say(1, base + 5 * MS, PresentTracker.INVALID);
        check(p.poll(t, base + 3 * P120) && p.inFlight() == 1, "the first's done");
        double[] d = taken(p);
        check(d[6] == 1 && Math.abs(d[9] - 5.0) < 1e-6, "its GPU time: " + d[6] + " " + d[9]);
        check(d[0] == 0 && d[1] == 0 && d[2] == 0 && d[3] == 0, "no frame's showing: " + d[0] + " " + d[1]);
        // (never done: let go at the limit, as one whose showing is never said)
        p.poll(t, base + P120 + 2 * MS + PresentTracker.RETIRE_NS);
        check(p.inFlight() == 1, "kept up to the limit");
        check(!p.poll(t, base + P120 + 2 * MS + PresentTracker.RETIRE_NS + 1) && p.inFlight() == 0, "let go past it");
        // (one that does say it: a frame never shown is told at once, whatever its GPU work does)
        frame(p, 3, base + 700 * MS, base + 700 * MS + P120, true, false);
        t.say(3, base + 703 * MS, base + 700 * MS + P120);
        frame(p, 4, base + 700 * MS + P120, base + 700 * MS + 2 * P120, true, true);
        t.say(4, PresentTracker.PENDING, PresentTracker.INVALID);
        p.poll(t, base + 750 * MS);
        d = taken(p);
        check(p.inFlight() == 0 && d[0] == 2 && d[1] == 1, "never shown, told: " + d[0] + " " + d[1]);
    }

    /** Paced frames alone: their GPU times told, no frame's showing (present frames 0), the top rate with them. */
    static void pacedOnlyTellsGpuAlone() {
        PresentTracker p = new PresentTracker();
        Times t = new Times();
        long base = 10_000 * MS;
        p.submit(1, base, base + 3 * MS, 3 * MS, base + 50 * MS, 50 * MS, 120f, 1, true, true, false, false, false, base);
        t.say(1, base + 4 * MS, base + 50 * MS);
        p.poll(t, base + 100 * MS);
        double[] d = new double[PresentTracker.FIELDS];
        check(p.take(d), "a GPU time to tell");
        check(d[0] == 0 && d[1] == 0 && d[3] == 0, "no present frame: " + d[0]);
        check(d[6] == 1 && d[11] == 120, "its GPU time and the top rate");
    }

    /**
     * LTPO: a swipe begun as the 24 Hz vote ends (not made under the vote: paced false; its swap still sleeping for the
     * slow display: gpu paced): counted active, at a low rate, its lateness jank, its GPU time without the sleep.
     */
    static void ltpoRampFirstActiveFrame() {
        PresentTracker p = new PresentTracker();
        Times t = new Times();
        long base = 11_000 * MS;
        long p24 = 41_666_667L;
        long shows = base + p24;
        p.submit(1, base, base + 40 * MS, 3 * MS, shows, p24, 120f, 1, false, true, true, true, false, base + 40 * MS);
        t.say(1, base + 42 * MS, shows + 2 * p24);
        p.poll(t, base + 300 * MS);
        double[] d = taken(p);
        check(d[0] == 1 && d[1] == 1 && d[2] == 2, "late two 24 Hz refreshes: jank: " + d[0] + " " + d[1] + " " + d[2]);
        check(d[3] == 1 && d[4] == 1 && d[5] == 1, "active, active jank, at a low rate: " + d[3] + " " + d[4] + " " + d[5]);
        check(d[6] == 1 && Math.abs(d[9] - 5.0) < 1e-6 && d[7] == 0, "GPU 5 ms, the dequeueBuffer sleep left out: " + d[9]);
    }

    /** After a rest of 2 s or more, a frame chained by its ask still owes its own shows: late past it, jank. */
    static void restGapChecksOwnDeadline() {
        PresentTracker p = new PresentTracker();
        Times t = new Times();
        long base = 12_000 * MS;
        frame(p, 1, base, base + P120, true, false);
        t.say(1, base + 3 * MS, base + P120);
        long shows = base + 2_500 * MS;
        frame(p, 2, shows - 6 * MS, shows, true, true);
        t.say(2, shows - 3 * MS, shows + 3 * P120);
        p.poll(t, shows + 10 * P120);
        double[] d = taken(p);
        check(d[0] == 2 && d[1] == 1 && d[2] == 3, "its own deadline missed by 3: " + d[1] + " " + d[2]);
    }

    /**
     * A spinner stepping every 100 ms at 120 Hz, the frames between its steps let go as showing nothing new (FrameMail's
     * quiet frames, never swapped): the step after them, chained to the one before by its asking for the next vsync,
     * would count the 11 refreshes the screen stood still on purpose as missed. Unchained, it owes its own shows.
     */
    static void quietFramesNotMissed() {
        long shows = 1000 * MS, step = 12 * P120;
        // (as before: chained, the still refreshes counted as missed)
        PresentTracker was = new PresentTracker();
        Times tw = new Times();
        frame(was, 1, shows - 4 * MS, shows, true, false);
        tw.say(1, shows - 2 * MS, shows);
        frame(was, 2, shows + step - 4 * MS, shows + step, true, false);
        tw.say(2, shows + step - 2 * MS, shows + step);
        was.poll(tw, shows + step + P120);
        double[] dw = taken(was);
        check(dw[1] == 1 && dw[2] == 11, "chained across the still refreshes: 11 missed beats: " + dw[1] + " " + dw[2]);

        PresentTracker p = new PresentTracker();
        Times t = new Times();
        frame(p, 1, shows - 4 * MS, shows, true, false);
        t.say(1, shows - 2 * MS, shows);
        p.submit(2, shows + step - 4 * MS, shows + step - 2 * MS, 2 * MS, shows + step, P120, 120f, 1, false, false, true,
                true, false, true, shows + step - 2 * MS);
        t.say(2, shows + step - 2 * MS, shows + step);
        p.poll(t, shows + step + P120);
        double[] d = taken(p);
        check(d[0] == 2 && d[1] == 0 && d[2] == 0, "after quiet frames, shown when it owed: no jank: " + d[1] + " " + d[2]);
        // (late against its own shows it still is)
        p.submit(3, shows + 2 * step - 4 * MS, shows + 2 * step - 2 * MS, 2 * MS, shows + 2 * step, P120, 120f, 1, false,
                false, true, true, false, true, shows + 2 * step - 2 * MS);
        t.say(3, shows + 2 * step - 2 * MS, shows + 2 * step);
        p.submit(4, shows + 3 * step - 4 * MS, shows + 3 * step - 2 * MS, 2 * MS, shows + 3 * step, P120, 120f, 1, false,
                false, true, true, false, true, shows + 3 * step - 2 * MS);
        t.say(4, shows + 3 * step - 2 * MS, shows + 3 * step + 2 * P120);
        p.poll(t, shows + 3 * step + 3 * P120);
        d = taken(p);
        check(d[1] == 1 && d[2] == 2, "after quiet frames, two refreshes past its own shows: 2 missed: " + d[1] + " " + d[2]);
        // (the frame after it chained again)
        frame(p, 5, shows + 3 * step + 2 * P120, shows + 3 * step + 3 * P120, true, true);
        t.say(5, shows + 3 * step + 3 * P120 - MS, shows + 3 * step + 5 * P120);
        p.poll(t, shows + 3 * step + 6 * P120);
        d = taken(p);
        check(d[1] == 1 && d[2] == 2, "the next chained to it: a refresh skipped between them counted: " + d[1] + " " + d[2]);
    }

    static void rateDiagnostics() {
        PresentTracker p = new PresentTracker();
        Times t = new Times();
        p.noteSettlingRedraw();
        p.noteSettlingRedraw();
        double[] d = taken(p);
        check(d[0] == 0 && d[18] == 2 && !p.take(d), "redraws alone, once");
        long[] periods = {P120, 11_111_111L, P60, P60};
        for (int i = 0; i < periods.length; i++) {
            long start = (1000 + i * 20) * MS;
            p.submit(i, start, start + MS, MS, start + periods[i], periods[i], 120f, 1, false, false,
                    i != 3, false, false, false, start + MS, i != 0, i >= 2);
            t.say(i, start + 2 * MS, start + periods[i]);
        }
        p.poll(t, 1100 * MS);
        d = taken(p);
        check(d[3] == 3 && d[5] == 2 && d[15] == 1, "90 and 60 below top, only 60 at or below 65");
        check(d[16] == 2 && d[17] == 1 && d[18] == 0, "active votes and settling only");
        p.noteSettlingRedraw();
        p.reset();
        check(!p.take(d), "reset drops a redraw");
        p.noteSettlingRedraw();
        d = taken(p);
        check(d[15] == 0 && d[16] == 0 && d[17] == 0 && d[18] == 1, "counts start over");
    }

    /** An active frame shown at its time, measured at {@code period}, under display mode {@code modeHz}. */
    private static void periodFrame(PresentTracker p, Times t, long id, long period, float modeHz, boolean active,
                                    boolean paced) {
        long start = (2000 + id * 40) * MS;
        p.submit(id, start, start + MS, MS, start + period, period, 120f, 1, paced, false, active, false, false, false,
                start + MS, false, false, modeHz);
        t.say(id, start + 2 * MS, start + period);
    }

    static void periodDiagnostics() {
        PresentTracker p = new PresentTracker();
        Times t = new Times();
        long p90 = 11_111_111L, p75 = 13_333_333L;
        // 120 Hz in no bucket; 90 Hz in the 82..96 one; 75 Hz in the 65..82 one; 60 Hz in the 65-or-less one
        periodFrame(p, t, 1, P120, 120f, true, false);
        periodFrame(p, t, 2, p90, 120f, true, false);
        periodFrame(p, t, 3, p75, 0f, true, false);
        periodFrame(p, t, 4, P60, 120f, true, false);
        // never counted: not active, or paced on purpose
        periodFrame(p, t, 5, 5 * MS, 120f, false, false);
        periodFrame(p, t, 6, 40 * MS, 120f, true, true);
        p.poll(t, 3000 * MS);
        double[] d = taken(p);
        check(d[3] == 4, "four active frames shown: " + d[3]);
        check(d[15] == 1, "only 60 at or below 65: " + d[15]);
        check(d[19] == 1, "only 90 in 82..96: " + d[19]);
        check(d[20] == 1, "only 75 in 65..82: " + d[20]);
        check(Math.abs(d[21] - P120 / 1e6) < 1e-9, "fewest ms the 120 Hz frame's: " + d[21]);
        check(Math.abs(d[22] - P60 / 1e6) < 1e-9, "most ms the 60 Hz frame's: " + d[22]);
        check(d[23] == 2, "90 and 60 off a 120 Hz mode, 75 with no mode said not: " + d[23]);

        // a 90 Hz mode: its 90 Hz frame on it, its 120 Hz frame off it
        periodFrame(p, t, 7, p90, 90f, true, false);
        periodFrame(p, t, 8, P120, 90f, true, false);
        p.poll(t, 3000 * MS);
        d = taken(p);
        check(d[19] == 1 && d[20] == 0 && d[15] == 0, "the 90 counted again after take: " + d[19]);
        check(d[23] == 1, "only 120 off a 90 Hz mode: " + d[23]);
        check(Math.abs(d[21] - P120 / 1e6) < 1e-9 && Math.abs(d[22] - p90 / 1e6) < 1e-9,
                "fewest and most start over: " + d[21] + " " + d[22]);

        // nothing active shown: the fewest and most stay 0, the counts none
        periodFrame(p, t, 9, P60, 120f, false, false);
        p.poll(t, 3000 * MS);
        d = taken(p);
        check(d[19] == 0 && d[20] == 0 && d[21] == 0 && d[22] == 0 && d[23] == 0, "no active frame: nothing");

        // the older submit says no mode: never off it
        long start = 2600 * MS;
        p.submit(10, start, start + MS, MS, start + P60, P60, 120f, 1, false, false, true, false, false, false,
                start + MS, false, false);
        t.say(10, start + 2 * MS, start + P60);
        p.poll(t, 3000 * MS);
        d = taken(p);
        check(d[15] == 1 && d[23] == 0, "no mode said: no mismatch");

        // a reset drops what was counted
        periodFrame(p, t, 11, p90, 120f, true, false);
        p.poll(t, 3000 * MS);
        p.reset();
        p.noteSettlingRedraw();
        d = taken(p);
        check(d[19] == 0 && d[21] == 0 && d[22] == 0 && d[23] == 0, "reset clears the period diagnostics");
    }

    // ---- why an active frame was jank: these scenarios, to the number, are present_settle_test.c's too ----

    private static final int NEVER_SHOWN = PresentTracker.NEVER_SHOWN, RATE_CHANGE = PresentTracker.RATE_CHANGE,
            CPU_LATE = PresentTracker.CPU_LATE, GPU_LATE = PresentTracker.GPU_LATE,
            SKIPPED_BEAT = PresentTracker.SKIPPED_BEAT, SYSTEM_LATE = PresentTracker.SYSTEM_LATE,
            UNKNOWN = PresentTracker.UNKNOWN, HOST_DRAWN = PresentTracker.HOST_DRAWN,
            DRAW_BLOCKED = PresentTracker.DRAW_BLOCKED;
    private static final int FOLLOWS = 1, QUIET = 2, REPLACED = 4, NO_DEADLINE = 8, NO_VSYNC = 16, PACED = 32, IDLE = 64, AGAIN = 128;
    private static final long NEVER = -1, UNSAID = -1, PENDING = -2, WHY_BASE = 20_000 * MS;
    private static PresentTracker why;
    private static Times whySaid;
    private static long whyId, whyV, period;
    private static float modeHz;
    private static long whySeed, totalJank;
    private static final long[] totals = new long[PresentTracker.CAUSES];

    private static void begin() {
        why = new PresentTracker();
        whySaid = new Times();
        whyId = 0;
        rate(P120, 120);
    }

    private static void rate(long periodNs, int hz) {
        period = periodNs;
        modeHz = hz;
    }

    /**
     * A frame drawn for vsync {@code v}, its drawing's {@code start} and {@code end} and the GPU's completion from there
     * (below 0 as the system says it), {@code cpu} of it running, to be shown at {@code shows}, its deadline a period
     * before, and shown at {@code present}. Each asks for the next.
     */
    private static void f(long v, long start, long end, long cpu, long gpu, long shows, long present, int flags) {
        long at = WHY_BASE + v;
        whyV = at;
        if ((flags & AGAIN) == 0) whyId++;
        boolean paced = (flags & PACED) != 0;
        why.submit(whyId, at + start, at + end, cpu, shows < 0 ? 0 : WHY_BASE + shows, period, 120f, 1, paced, paced,
                (flags & IDLE) == 0, true, (flags & FOLLOWS) != 0, (flags & QUIET) != 0, at + end, false, false, modeHz,
                shows < 0 || (flags & NO_DEADLINE) != 0 ? 0 : WHY_BASE + shows - period,
                (flags & NO_VSYNC) != 0 ? 0 : at, (flags & REPLACED) != 0);
        whySaid.say(whyId, gpu < 0 ? gpu : at + gpu, present < 0 ? present : WHY_BASE + present);
    }

    private static void swapped(long done, long cpu) {
        why.swappedLast(whyV + done, cpu);
    }

    private static void host() {
        why.noteHostFrame();
    }

    private static void settle() {
        why.poll(whySaid, whyV);
    }

    private static void reset() {
        why.reset();
    }

    /** What settled: its active jank, and whether the causes sum to it. */
    private static double[] whyTaken(String what) {
        settle();
        double[] d = taken(why);
        double sum = 0;
        for (int k = 0; k < PresentTracker.CAUSES; k++) sum += d[PresentTracker.CAUSE_AT + k];
        check(sum == d[4], what + ": the causes sum to the active jank: " + sum + " of " + d[4]);
        return d;
    }

    private static void expect(int cause, int n, String what) {
        double[] d = whyTaken(what);
        check(d[4] == n && d[PresentTracker.CAUSE_AT + cause] == n, what + ": " + n + " of cause " + cause + " in "
                + java.util.Arrays.toString(java.util.Arrays.copyOfRange(d, PresentTracker.CAUSE_AT, PresentTracker.FIELDS)));
    }

    /** One of each. */
    private static void expect2(int one, int other, String what) {
        double[] d = whyTaken(what);
        check(d[4] == 2 && d[PresentTracker.CAUSE_AT + one] == 1 && d[PresentTracker.CAUSE_AT + other] == 1,
                what + ": causes " + one + " and " + other + " in "
                + java.util.Arrays.toString(java.util.Arrays.copyOfRange(d, PresentTracker.CAUSE_AT, PresentTracker.FIELDS)));
    }

    private static void sums() {
        double[] d = whyTaken("random");
        totalJank += (long) d[4];
        for (int k = 0; k < PresentTracker.CAUSES; k++) totals[k] += (long) d[PresentTracker.CAUSE_AT + k];
        whySaid.said.clear();
    }

    private static int pick(int n) {
        whySeed = whySeed * 6364136223846793005L + 1442695040888963407L;
        return (int) ((whySeed >>> 33) % n);
    }

    /** Never shown. */
    static void whyNeverShown() {
        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        f(P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 3 * P120, NEVER, FOLLOWS);
        expect(NEVER_SHOWN, 1, "never shown");
    }

    /** The display's rate changed: only the refresh the shorter period alone counts, and only up to 120 Hz. */
    static void whyRateChange() {
        begin();
        rate(P60, 60);
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P60, 2 * P60, 0);
        rate(P120, 120);
        f(P60, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 3 * P60, 3 * P60, FOLLOWS);
        expect(RATE_CHANGE, 1, "60 to 120 Hz: the first frame 16.7 ms on");

        begin();
        rate(P60, 60);
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P60, 2 * P60, 0);
        rate(P120, 120);
        f(P60, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 3 * P60, 4 * P60, FOLLOWS);
        expect(SYSTEM_LATE, 1, "60 to 120 Hz, 33 ms on: a miss of its own");

        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        rate(P60, 60);
        f(P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120 + P60, 2 * P120 + P60, FOLLOWS);
        expect(RATE_CHANGE, 0, "120 to 60 Hz: 16.7 ms on, nothing missed");

        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        rate(P60, 60);
        f(P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120 + P60, 2 * P120 + 2 * P60, FOLLOWS);
        expect(SYSTEM_LATE, 1, "120 to 60 Hz, 33 ms on: a miss of its own");

        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        rate(P120 - P120 / 20, 120);
        f(P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 3 * P120, 2 * P120 + P120 * 149 / 100, FOLLOWS);
        expect(SYSTEM_LATE, 1, "a period 5% off is the same rate, said a little apart");
    }

    /** Drawn after its limit: by the thread's work, or by what it waited for. */
    static void whyThreadLate() {
        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        f(P120, 1 * MS, 10 * MS, 9 * MS, 11 * MS, 3 * P120, 4 * P120, FOLLOWS);
        expect(CPU_LATE, 1, "9 ms of work past the deadline");

        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        f(P120, 1 * MS, 10 * MS, 2 * MS, 11 * MS, 3 * P120, 4 * P120, FOLLOWS);
        expect(DRAW_BLOCKED, 1, "2 ms of work in 9: in time but for the wait");

        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        f(P120, 1 * MS, 10 * MS, UNSAID, 11 * MS, 3 * P120, 4 * P120, FOLLOWS);
        expect(CPU_LATE, 1, "the thread's CPU time not known");

        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        f(P120, 9 * MS, 14 * MS, 1 * MS, 15 * MS, 3 * P120, 4 * P120, FOLLOWS);
        expect(CPU_LATE, 1, "begun after the deadline, whatever it then waited for");

        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        f(P120, 1 * MS, 10 * MS, 30 * MS, 11 * MS, 3 * P120, 4 * P120, FOLLOWS);
        expect(CPU_LATE, 1, "more CPU than time (the clocks' grain): no wait");

        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        f(P120, 1 * MS, P120, 7 * MS, P120, 3 * P120, 4 * P120, FOLLOWS);
        expect(SYSTEM_LATE, 1, "drawn and completed right at the deadline: in time");
    }

    /** Handed over in time: the GPU's completion says which. */
    static void whyGpuOrSystem() {
        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        f(P120, 1 * MS, 3 * MS, 2 * MS, 10 * MS, 3 * P120, 4 * P120, FOLLOWS);
        expect(GPU_LATE, 1, "the GPU done past the deadline");

        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        f(P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 3 * P120, 4 * P120, FOLLOWS);
        expect(SYSTEM_LATE, 1, "all in time, shown late");

        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        f(P120, 1 * MS, 3 * MS, 2 * MS, UNSAID, 3 * P120, 4 * P120, FOLLOWS);
        f(2 * P120, 1 * MS, 3 * MS, 2 * MS, PENDING, 4 * P120, 6 * P120, FOLLOWS);
        f(3 * P120, 1 * MS, 3 * MS, 2 * MS, 0, 5 * P120, 8 * P120, FOLLOWS);
        expect(UNKNOWN, 3, "the GPU's completion never said, not said yet, before the drawing began");
    }

    /** A pipeline a refresh behind throughout: each frame past its own deadline, none of the later ones late for it. */
    static void whyLimitMovesOn() {
        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        f(P120, 1 * MS, 10 * MS, 9 * MS, 11 * MS, 3 * P120, 4 * P120, FOLLOWS);
        f(2 * P120, 1 * MS, 10 * MS, 9 * MS, 11 * MS, 4 * P120, 5 * P120, FOLLOWS);
        expect(CPU_LATE, 1, "the step to the later pipeline");
        f(3 * P120, 1 * MS, 10 * MS, 9 * MS, 11 * MS, 5 * P120, 7 * P120, FOLLOWS);
        expect(SYSTEM_LATE, 1, "ready for the refresh it was due at");
        f(4 * P120, 1 * MS, 27 * MS, 26 * MS, 28 * MS, 6 * P120, 9 * P120, FOLLOWS);
        expect(CPU_LATE, 1, "past the limit moved on");
    }

    /** On time by its own shows, that one itself refreshes on. */
    static void whyTargetApart() {
        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        f(2 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 4 * P120, 4 * P120, 0);
        expect(SKIPPED_BEAT, 1, "begun two vsyncs on");

        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        f(P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 4 * P120, 4 * P120, FOLLOWS);
        expect(SYSTEM_LATE, 1, "begun at the next vsync, given a later refresh");

        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        f(2 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 4 * P120, 4 * P120, FOLLOWS);
        expect(UNKNOWN, 1, "following a frame not seen here");

        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        f(2 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 4 * P120, 4 * P120, NO_VSYNC);
        expect(UNKNOWN, 1, "no vsync said");

        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        rate(P120, 60);
        f(2 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 4 * P120, 4 * P120, 0);
        expect(UNKNOWN, 1, "the display's mode at 60 Hz, the vsyncs one of its refreshes apart");
        f(6 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 8 * P120, 8 * P120, 0);
        expect(SKIPPED_BEAT, 1, "two of its refreshes apart");

        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        f(2 * P120, 1 * MS, 10 * MS, 9 * MS, 11 * MS, 4 * P120, 5 * P120, 0);
        expect(CPU_LATE, 1, "begun late and late by its own shows: what made it late");
    }

    /** One between replaced as it waited for the drawing thread: what held the thread. */
    static void whyReplaced() {
        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        swapped(20 * MS, 3 * MS);
        f(2 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 4 * P120, 4 * P120, FOLLOWS | REPLACED);
        expect(DRAW_BLOCKED, 1, "the swap before stood past the replaced frame's limit");

        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        swapped(20 * MS, 18 * MS);
        f(2 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 4 * P120, 4 * P120, FOLLOWS | REPLACED);
        expect(CPU_LATE, 1, "it worked past it");

        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        f(2 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 4 * P120, 4 * P120, FOLLOWS | REPLACED);
        expect(CPU_LATE, 1, "what held it not seen");

        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        swapped(20 * MS, 3 * MS);
        f(2 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 4 * P120, 4 * P120, FOLLOWS | REPLACED | NO_DEADLINE);
        expect(CPU_LATE, 1, "no deadline to hold it to");

        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        swapped(30 * MS, 3 * MS);
        f(2 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, UNSAID, 4 * P120, FOLLOWS | REPLACED);
        expect(CPU_LATE, 1, "nor shows");

        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        f(2 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 4 * P120, 4 * P120, FOLLOWS | REPLACED);
        f(2 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 4 * P120, 4 * P120, FOLLOWS | AGAIN);
        expect(CPU_LATE, 1, "the same frame said again keeps it");
    }

    /** Unchained, its refresh held by a frame before shown late: that frame's cause. */
    static void whyHeldByBefore() {
        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 10 * MS, 2 * P120, 4 * P120, 0);
        f(P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 3 * P120, 5 * P120, QUIET);
        expect(GPU_LATE, 2, "the GPU's lateness before it");

        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 10 * MS, 2 * P120, 4 * P120, 0);
        f(P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 3 * P120, 5 * P120, FOLLOWS);
        f(2 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 4 * P120, 6 * P120, QUIET);
        expect(GPU_LATE, 2, "through one that kept its pace");

        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 4 * P120, PACED);
        f(P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 3 * P120, 5 * P120, QUIET);
        expect(UNKNOWN, 1, "a paced frame before it: no cause known");

        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 10 * MS, 2 * P120, 4 * P120, 0);
        f(P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 3 * P120, 6 * P120, QUIET);
        expect2(GPU_LATE, SYSTEM_LATE, "a refresh later than that one held it: its own");

        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        f(P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 3 * P120, QUIET);
        expect(UNKNOWN, 1, "that one on time: no cause to give");

        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 10 * MS, 2 * P120, 4 * P120, 0);
        f(3 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 4 * P120 + P120 * 8 / 10, 4 * P120 + P120 * 14 / 10, QUIET);
        expect2(GPU_LATE, SYSTEM_LATE, "its refresh not the one held: its own");

        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 10 * MS, 2 * P120, 4 * P120, 0);
        f(3 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 5 * P120, 5 * P120, 0);
        f(4 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 5 * P120, 6 * P120, QUIET);
        expect2(GPU_LATE, UNKNOWN, "one on time since: the earlier cause over");
    }

    /** No shows or no deadline: only what is certain without them. */
    static void whyLittleSaid() {
        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        f(2 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, UNSAID, 4 * P120, 0);
        expect(SKIPPED_BEAT, 1, "no shows: the vsyncs account for all of it");

        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        f(2 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, UNSAID, 5 * P120, 0);
        expect(UNKNOWN, 1, "the vsyncs account for one of two");

        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        f(P120, 1 * MS, 30 * MS, 28 * MS, 31 * MS, UNSAID, 5 * P120, FOLLOWS);
        expect(CPU_LATE, 1, "still working as it was due on the screen");

        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        f(P120, 1 * MS, 30 * MS, 2 * MS, 31 * MS, UNSAID, 5 * P120, FOLLOWS);
        expect(UNKNOWN, 1, "still drawing then, waiting: which made it late not certain");

        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        f(P120, 1 * MS, 10 * MS, 9 * MS, 11 * MS, UNSAID, 4 * P120, FOLLOWS);
        expect(UNKNOWN, 1, "drawn before it was due: no deadline to hold it to");

        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        f(P120, 1 * MS, 30 * MS, 28 * MS, 31 * MS, UNSAID, 5 * P120, FOLLOWS | NO_VSYNC);
        expect(UNKNOWN, 1, "nor a vsync: when it was due not known");

        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        f(P120, 1 * MS, 10 * MS, 9 * MS, 11 * MS, 3 * P120, 4 * P120, FOLLOWS | NO_DEADLINE);
        f(2 * P120, 1 * MS, 40 * MS, 39 * MS, 41 * MS, 4 * P120, 7 * P120, FOLLOWS | NO_DEADLINE);
        expect2(UNKNOWN, CPU_LATE, "shows with no deadline: past when it was due alone");
    }

    /** The host drew the frames between alone: no gap on the screen. */
    static void whyHostDrawn() {
        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        host();
        f(36 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 38 * P120, 38 * P120, 0);
        expect(HOST_DRAWN, 1, "on time after 35 frames of the host's");
        f(38 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 40 * P120, 40 * P120, 0);
        expect(SKIPPED_BEAT, 1, "said of the next frame alone");

        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        host();
        f(36 * P120, 1 * MS, 3 * MS, 2 * MS, 10 * MS, 38 * P120, 39 * P120, 0);
        expect(GPU_LATE, 1, "late by its own shows: its own");

        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        host();
        f(36 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, UNSAID, 38 * P120, 0);
        expect(HOST_DRAWN, 1, "no shows said");

        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        host();
        f(36 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 38 * P120, 38 * P120, 0);
        f(36 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 38 * P120, 38 * P120, AGAIN);
        expect(HOST_DRAWN, 1, "the same frame said again keeps it");
    }

    /** Only active frames have a cause, and a reset keeps what was counted, carrying nothing over. */
    static void whyActiveAlone() {
        begin();
        f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
        f(P120, 1 * MS, 3 * MS, 2 * MS, 10 * MS, 3 * P120, 4 * P120, FOLLOWS | IDLE);
        f(2 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 4 * P120, NEVER, FOLLOWS | IDLE);
        expect(GPU_LATE, 0, "not active: no cause");
        f(10 * P120, 1 * MS, 3 * MS, 2 * MS, 10 * MS, 12 * P120, 14 * P120, 0);
        settle();
        host();
        reset();
        f(11 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 13 * P120, 13 * P120, 0);
        f(12 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 14 * P120, 16 * P120, FOLLOWS);
        expect2(GPU_LATE, SYSTEM_LATE, "the one before the reset, and one after");
        f(20 * P120, 1 * MS, 3 * MS, 2 * MS, 10 * MS, 22 * P120, 24 * P120, 0);
        settle();
        reset();
        f(21 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 23 * P120, 25 * P120, 0);
        expect2(GPU_LATE, SYSTEM_LATE, "nor held by one from before it");
    }

    /** Frames of every kind at random: the causes always sum to the active jank, and to what the C version counts. */
    static void whyRandom() {
        begin();
        long at = 0, shown = 0;
        totalJank = 0;
        whySeed = 1;
        for (int n = 1; n <= 40000; n++) {
            boolean fast = pick(40) != 0;
            if (pick(60) == 0) rate(fast ? P120 : P60, pick(3) == 0 ? 60 : 120);
            long p = period;
            at += (pick(6) == 0 ? 2 + pick(3) : 1) * p;
            long start = pick(12) * MS, end = start + (1 + pick(14)) * MS, cpu = pick(9) == 0 ? UNSAID : pick(14) * MS;
            long gpu = pick(12) == 0 ? (pick(2) == 0 ? UNSAID : 0) : end + pick(10) * MS;
            long shows = pick(10) == 0 ? UNSAID : at + (2 + (pick(9) == 0 ? 1 : 0)) * p;
            long present = at + (2 + (pick(3) == 0 ? pick(4) : 0)) * p;
            if (present < shown + p) present = shown + p;
            int flags = pick(5) != 0 ? FOLLOWS : 0;
            if (pick(15) == 0) flags |= QUIET;
            if (pick(8) == 0) flags |= REPLACED;
            if (pick(12) == 0) flags |= NO_DEADLINE;
            if (pick(12) == 0) flags |= NO_VSYNC;
            if (pick(30) == 0) flags |= PACED;
            if (pick(8) == 0) flags |= IDLE;
            if (pick(25) == 0) flags |= AGAIN;
            if (pick(20) == 0) host();
            boolean never = pick(30) == 0;
            f(at, start, end, cpu, gpu, shows, never ? NEVER : present, flags);
            if (!never) shown = present;
            if (pick(4) == 0) swapped(end + pick(30) * MS, pick(20) * MS);
            if (pick(3) == 0) sums();
            if (pick(900) == 0) reset();
        }
        sums();
        long[] want = {1027, 1, 2065, 760, 238, 1223, 3222, 140, 565};
        long all = 0;
        for (long w : want) all += w;
        check(java.util.Arrays.equals(totals, want) && totalJank == all, "random: " + java.util.Arrays.toString(totals));
    }

    /**
     * The host's self-drive through the threads' own hand-over (FrameMail, DriveScheduler, as MBView.drawOnGl): the app
     * hands a frame over and sleeps, the host draws one each refresh for 35, the app wakes. A new frame at every refresh,
     * and the app's second still counted 35 missed (the count is not changed here): said host drawn.
     */
    static void hostDriveIsNoGap() {
        final boolean[] made = {false}, pending = {false};
        FrameMail<String> m = new FrameMail<>(new FrameMail.Frames<String>() {
            @Override public boolean publish() { boolean w = made[0]; made[0] = false; pending[0] |= w; return w; }
            @Override public boolean quiet() { return false; }
            @Override public void dropMade() {}
            @Override public boolean take(boolean shown) { boolean w = pending[0]; pending[0] = false; return w; }
            @Override public void dropPending() {}
            @Override public int built() { return -1; }
            @Override public void merged(int from, int to) {}
            @Override public String frameName() { return null; }
            @Override public void dropped(java.util.List<String> glyphs) {}
            @Override public void failed(RuntimeException e) { throw e; }
        });
        m.contextTold(m.contextMade());
        DriveScheduler drive = new DriveScheduler();
        FrameTelemetry telemetry = new FrameTelemetry();
        begin();
        int hosts = 0;
        for (int k = 0; k <= 36; k++) {
            long v = WHY_BASE + k * P120;
            if (k == 0 || k == 36) {
                boolean driving = k == 0;
                FramePacer.Begun b = telemetry.begin(new long[] {v, v + 2 * P120, v + P120}, v, true, 0, P120, null);
                drive.stop();
                if (driving) drive.start(true, 1);
                made[0] = true;
                m.handOver(b.shows, new java.util.ArrayList<>(), false, new FrameMail.Motion(true, driving, b.following,
                        false, 0, P120, 120f, false, false, 120f, b.vsync, b.deadline));
                telemetry.noteFrameEnded(false);
                drive.afterHandOver(driving);
            } else {
                drive.onVsync(1, v, v + 2 * P120, true, false);
            }
            FrameMail.Taken<String> t = m.take();
            if (t.took) {
                FrameMail.Motion mo = t.motion;
                why.submit(k, v + MS, v + 3 * MS, 2 * MS, t.shows, mo.periodNs, mo.topRate, mo.continuityGen, mo.paced,
                        false, mo.active, mo.askedNext, mo.following, t.afterQuiet, v + 3 * MS, false, false,
                        mo.displayModeHz, mo.deadlineNs, mo.vsyncNs, t.replaced);
            } else if (drive.takePending() != null) {
                why.noteHostFrame();
                hosts++;
                drive.afterDriveDrawn(1, true, false);
            }
            whySaid.say(k, v + 5 * MS, v + 2 * P120);
        }
        why.poll(whySaid, WHY_BASE + 40 * P120);
        double[] d = taken(why);
        check(hosts == 35 && d[0] == 2 && d[1] == 1 && d[2] == 35, "one gap of the host's 35 frames: " + hosts + " " + d[2]);
        check(d[4] == 1 && d[PresentTracker.CAUSE_AT + HOST_DRAWN] == 1, "host drawn");
    }

    public static void main(String[] args) {
        whyNeverShown();
        whyRateChange();
        whyThreadLate();
        whyGpuOrSystem();
        whyLimitMovesOn();
        whyTargetApart();
        whyReplaced();
        whyHeldByBefore();
        whyLittleSaid();
        whyHostDrawn();
        whyActiveAlone();
        hostDriveIsNoGap();
        whyRandom();
        periodDiagnostics();
        rateDiagnostics();
        quietFramesNotMissed();
        silentDeviceTellsNothing();
        shownNeverSaidTellsGpuAlone();
        pacedOnlyTellsGpuAlone();
        ltpoRampFirstActiveFrame();
        restGapChecksOwnDeadline();
        deadlineMiss();
        onTime();
        gapNotDoubleCounted();
        steadyOffsetIsNotJank();
        neverShown();
        pendingRetired();
        unreadRetired();
        pacedStripsSleep();
        gpuBounds();
        timedTrueGpu();
        activeLowHz();
        resetClears();
        chainRules();
        ringBounds();
        if (failed > 0) {
            System.err.println("PresentTrackerTest: " + failed + " failed");
            System.exit(1);
        }
        System.out.println("PresentTrackerTest: ok");
    }
}
