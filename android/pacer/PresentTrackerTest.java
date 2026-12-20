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

    public static void main(String[] args) {
        periodDiagnostics();
        rateDiagnostics();
        quietFramesNotMissed();
        silentDeviceTellsNothing();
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
