package dev.invar;

import java.io.BufferedReader;
import java.io.FileReader;
import java.io.IOException;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.List;
import java.util.PriorityQueue;

/**
 * MBView's pacing (FramePacer) on a clock of the test's own: the display's vsyncs on a grid, the main thread's queue
 * and Choreographer's callbacks, the drawing thread's frames (their work), the GPU behind it and the surface's buffers
 * as SurfaceFlinger takes them at the vsyncs (a buffer shown no sooner than the time eglPresentationTimeANDROID said).
 * What the app asks for is said by each run: a motion (every frame asks for the next until it ends), keys struck. The
 * same run gives the same frames on every machine: nothing reads the machine's clock or its threads.
 *
 * What is asserted is what a person sees: while the app asks for a frame at each vsync, each refresh shows a new one
 * (a refresh with none is a stutter), and the surface says the display's highest rate while something moves and while
 * the field is typed into. Run: scripts/framepacer_test.sh.
 */
public final class FramePacerTest {
    // ---- the simulated phone ----

    /** What the app does in a frame built for {@code now} (ms): its work on the drawing thread and the GPU's (ms), and
     * whether it asks for another. */
    interface App {
        double work(int frame, double now);

        double gpu(int frame, double now);

        boolean more(int frame, double now);

        /** The rate what moves on by the clock alone needs, said by the frame (MBView.framesPaced; 0 none): its next
         * woken for, at the vsync before the one that many frames a second on (MBView.wakeAt). */
        default float paced(int frame, double now) {
            return 0;
        }
    }

    static final class Event implements Comparable<Event> {
        final long at;
        final long seq;
        final Runnable run;

        Event(long at, long seq, Runnable run) {
            this.at = at;
            this.seq = seq;
            this.run = run;
        }

        @Override
        public int compareTo(Event o) {
            return at != o.at ? Long.compare(at, o.at) : Long.compare(seq, o.seq);
        }
    }

    static final class Phone implements FramePacer.Platform {
        final double hz;
        final long period;
        /** how many buffers SurfaceFlinger's queue holds for the surface, the one shown among them (triple buffering) */
        final int buffers;
        /** whether eglSwapBuffers waits for the frame before's GPU work (a driver that throttles so) */
        final boolean swapWaitsGpu;
        /** how long after requestRender the drawing thread begins the frame (ns) */
        final long wake;
        final FramePacer pacer;
        App app;
        boolean typing;
        /** whether GL adaptive glass is currently settling */
        boolean glSettling;
        /** whether a native view's picture recently redrew */
        boolean pictureActive;
        /** optional LTPO display model: framePeriod switches to 1/rate when rate > 0 */
        boolean ltpo;
        /** decouples producer from swap blocking so mailbox overwrites (swapDrops) are observable */
        boolean mailboxDrops;
        /** if > 0, next N Platform.setRate calls fail (return false) */
        int failNextSetRate;
        /** optional test hook: ignore setRate calls and pin SurfaceFlinger at the given rate (> 0) for negative controls */
        float pinRate;
        /** optional callback invoked right after pacer.ended() in drawFrame with (externalDemand, rate) */
        java.util.function.BiConsumer<Boolean, Float> onFrameEnded;

        long now;
        long lastVsyncAt;
        long seq;
        final PriorityQueue<Event> events = new PriorityQueue<>();
        boolean onMain;
        /** Choreographer's callbacks for the next vsync (posted on the main thread) */
        List<Runnable> nextVsync = new ArrayList<>();
        /** Optional CALLBACK_INSETS_ANIMATION hook run in the same doFrame after nextVsync callbacks. */
        Runnable onInsets;
        int vsyncPosts;
        /** the drawing thread: busy until, its queued events (queueEvent), a frame requested */
        long drawingFree;
        long blockedSince = -1;
        long swapWaitMaxNs;
        int swapDrops;
        final ArrayDeque<Runnable> drawingQueue = new ArrayDeque<>();
        boolean renderRequested;
        boolean drawingScheduled;
        long gpuFree;
        long gpuLastEnd;
        /** buffers queued and not yet shown: each its ready time and the time it may be shown from */
        final ArrayDeque<long[]> queued = new ArrayDeque<>();
        int frames;
        /** the vsyncs (their index) each showed a new frame at; the app's frames' work (ms), by frame */
        final List<Long> shownAt = new ArrayList<>();
        final List<double[]> drawn = new ArrayList<>();
        /** the rate said, as it changed: (time ns, rate) */
        final List<double[]> rates = new ArrayList<>();
        float rate;

        Phone(double hz, int buffers, boolean swapWaitsGpu, long wake) {
            this.hz = hz;
            this.period = Math.round(1e9 / hz);
            this.buffers = buffers;
            this.swapWaitsGpu = swapWaitsGpu;
            this.wake = wake;
            this.pacer = new FramePacer(this);
            pacer.framePeriod = period;
            pacer.topRate = (float) hz;
            // the display's vsyncs, from the first after 0
            at(period, this::vsync);
        }

        void at(long t, Runnable r) {
            events.add(new Event(t, seq++, r));
        }

        void main(long t, Runnable r) {
            at(t, () -> {
                onMain = true;
                r.run();
                onMain = false;
            });
        }

        void runUntil(long end) {
            while (!events.isEmpty() && events.peek().at <= end) {
                Event e = events.poll();
                now = e.at;
                e.run.run();
            }
            now = end;
        }

        long currentPeriod() {
            return ltpo && rate > 0 ? Math.round(1e9 / rate) : period;
        }

        /** A vsync: what SurfaceFlinger shows at it, then Choreographer's callbacks on the main thread. */
        void vsync() {
            long v = now;
            lastVsyncAt = v;
            long idx = v / period;
            long sfStep = ltpo ? 1 : (rate > 0 ? Math.max(1, Math.round(hz / rate)) : 1);
            // SurfaceFlinger pulls a buffer at the voted refresh cadence
            if ((idx % sfStep == 0) && !queued.isEmpty()) {
                long[] b = queued.peek();
                if (b[0] <= v && b[1] <= v) {
                    queued.poll();
                    shownAt.add(idx);
                    bufferFreed();
                }
            }
            List<Runnable> cbs = nextVsync;
            nextVsync = new ArrayList<>();
            onMain = true;
            for (Runnable r : cbs) r.run();
            if (onInsets != null) onInsets.run();
            onMain = false;
            at(v + currentPeriod(), this::vsync);
        }

        long vsyncTime() {
            return lastVsyncAt != 0 ? lastVsyncAt : (now / period) * period;
        }

        void scheduleWake(double baseMs, double delayMs, boolean pacedOnly) {
            double atMs = baseMs + delayMs;
            FramePacer.WakeReq req = pacer.scheduleWake(atMs, pacedOnly);
            if (req == null) return;
            double leadMs = atMs - now / 1e6 - 2 * (pacer.framePeriod / 1e6);
            long fireAt = now + Math.round(Math.max(0.0, leadMs) * 1e6);
            main(fireAt, () -> wakeAt(req));
        }

        void wakeAt(FramePacer.WakeReq req) {
            if (!pacer.isWakeCurrent(req)) return;
            Runnable cb = new Runnable() {
                @Override
                public void run() {
                    if (pacer.fireWake(req, lastVsyncAt, lastVsyncAt + 2 * currentPeriod()) == 1) {
                        nextVsync.add(this);
                    }
                }
            };
            nextVsync.add(cb);
        }

        // ---- FramePacer.Platform ----

        @Override public long nanoTime() { return now; }

        @Override public boolean onMain() { return onMain; }

        @Override public void postMain(Runnable r) { main(now, r); }

        @Override public void postVsync() {
            postVsync(0L);
        }

        @Override public void postVsync(long gen) {
            vsyncPosts++;
            // Android 13's: told with its preferred timeline, shown two vsyncs on (the app's frame deadline)
            nextVsync.add(() -> pacer.vsyncCame(vsyncTime(), vsyncTime() + 2 * currentPeriod(), gen));
        }

        @Override public void atNextVsyncOnDrawing(Runnable r) {
            main(now, () -> nextVsync.add(() -> {
                drawingQueue.add(r);
                kickDrawing();
            }));
        }

        int renderRequests;

        @Override public void requestRender() {
            renderRequests++;
            renderRequested = true;
            kickDrawing();
        }

        @Override public boolean setRate(float r) {
            if (failNextSetRate > 0) {
                failNextSetRate--;
                return false;
            }
            if (pinRate > 0) {
                rate = pinRate;
                rates.add(new double[] {now, pinRate});
                return true;
            }
            rate = r;
            if (ltpo) pacer.framePeriod = r > 0 ? Math.round(1e9 / r) : period;
            rates.add(new double[] {now, r});
            return true;
        }

        @Override public boolean typing() { return typing; }

        @Override public boolean glSettling() { return glSettling; }

        @Override public boolean pictureActive() { return pictureActive; }

        void postDrawing(Runnable r) {
            drawingQueue.add(r);
            kickDrawing();
        }

        /** A key struck at {@code t} (MBView.typeToApp, on the main thread): typing begun or kept on, a frame wanted. */
        void type(long t) {
            main(t, () -> {
                if (pacer.typed()) postDrawing(pacer::typingChanged);
                pacer.wantFrame();
            });
        }

        // ---- the drawing thread ----

        void kickDrawing() {
            if (drawingScheduled || drawingFree == BLOCKED) return;
            if (drawingQueue.isEmpty() && !renderRequested) return;
            drawingScheduled = true;
            at(Math.max(now + wake, drawingFree), this::drawingStep);
        }

        void drawingStep() {
            drawingScheduled = false;
            if (drawingFree > now) {
                kickDrawing();
                return;
            }
            // GLSurfaceView's guarded run: queued events first, then a frame where one is requested
            while (!drawingQueue.isEmpty()) drawingQueue.poll().run();
            if (renderRequested) {
                renderRequested = false;
                drawFrame();
            }
            kickDrawing();
        }

        static final long BLOCKED = Long.MAX_VALUE / 4;

        /** MBView.onDrawFrame's app frame (not a picture alone, not a shot): its work, then eglSwapBuffers. */
        void drawFrame() {
            FramePacer.Taken tk = pacer.takeRender();
            if (!tk.app && !tk.pictured) return;
            long[] vat = tk.vsyncAt;
            if (tk.pictured && !tk.app) {
                pacer.redrawn();
                return;
            }
            long began = now;
            FramePacer.Begun b = pacer.begin(vat, began, tk.external);
            pacer.clearWake();
            int f = frames++;
            double work = app.work(f, b.now);
            boolean more = app.more(f, b.now);
            float paced = app.paced(f, b.now);
            long cpuEnd = began + Math.round(work * 1e6);
            // (the thread busy with it till its work is done: what comes meanwhile, a vsync, comes as it works)
            drawingFree = cpuEnd;
            at(cpuEnd, () -> {
                if (paced > 0) {
                    long every = Math.max(1, Math.round(hz / paced));
                    scheduleWake(b.now, (every - 0.5) * 1000.0 / hz, true);
                }
                pacer.ended(more, false, b.following, paced, b.externalDemand);
                if (onFrameEnded != null) onFrameEnded.accept(b.externalDemand, rate);
                // the GPU draws it after the frame before's; swapped, the buffer is queued
                long gpuStart = Math.max(cpuEnd, gpuFree);
                long gpuEnd = gpuStart + Math.round(app.gpu(f, b.now) * 1e6);
                gpuFree = gpuEnd;
                long swapDone = swapWaitsGpu ? Math.max(cpuEnd, gpuLastEnd) : cpuEnd;
                gpuLastEnd = gpuEnd;
                long showFrom = b.shows != 0 ? b.shows - currentPeriod() / 2 : 0;
                if (queued.size() >= buffers) {
                    queued.poll();
                    swapDrops++;
                }
                queued.add(new long[] {gpuEnd, showFrom});
                drawn.add(new double[] {b.now, work});
                // (a buffer to draw the next into: the queue holds `buffers`, one of them shown)
                if (!mailboxDrops && queued.size() >= buffers - 1) {
                    drawingFree = BLOCKED;
                    blockedSince = cpuEnd;
                } else {
                    drawingFree = swapDone;
                }
                kickDrawing();
            });
        }

        /** A buffer shown frees one: the drawing thread waiting on it goes on. */
        void bufferFreed() {
            if (drawingFree == BLOCKED && queued.size() < buffers - 1) {
                if (blockedSince >= 0) {
                    swapWaitMaxNs = Math.max(swapWaitMaxNs, now - blockedSince);
                    blockedSince = -1;
                }
                drawingFree = now;
                kickDrawing();
            }
        }
    }

    // ---- runs ----

    /** The refreshes from {@code from} until {@code to} (ns) that showed no new frame (their vsyncs' index). */
    static List<Long> missed(Phone ph, long from, long to) {
        List<Long> out = new ArrayList<>();
        long first = from / ph.period + 1, last = to / ph.period;
        int i = 0;
        for (long k = first; k <= last; k++) {
            while (i < ph.shownAt.size() && ph.shownAt.get(i) < k) i++;
            if (i >= ph.shownAt.size() || ph.shownAt.get(i) != k) out.add(k);
        }
        return out;
    }

    /** A motion from {@code start} for {@code ms}: each frame `work` and `gpu` (ms), asking for the next while it goes. */
    static Phone motion(Phone ph, double startMs, double ms, App app) {
        ph.app = app;
        long start = Math.round(startMs * 1e6);
        ph.main(start, ph.pacer::wantFrame);
        ph.runUntil(start + Math.round((ms + 200) * 1e6));
        return ph;
    }

    static App steady(double work, double gpu, double untilMs) {
        return new App() {
            @Override public double work(int f, double now) { return work; }

            @Override public double gpu(int f, double now) { return gpu; }

            @Override public boolean more(int f, double now) { return now < untilMs; }
        };
    }

    static int failures;

    static void check(String what, boolean ok, String said) {
        System.out.println((ok ? "ok   " : "FAIL ") + what + (said.isEmpty() ? "" : ": " + said));
        if (!ok) failures++;
    }

    /**
     * The known list: what is wrong now and known, run and said every run (KNOWN). Its count `now` is to be the one it
     * was `owed` at when it was found: worse fails, and so does better (mended: bring `owed` down to it, at 0 take it
     * off the list and assert it). The list only gets shorter.
     */
    static void owed(String what, int now, int owed, String said) {
        String verdict = now > owed ? "FAIL (worse) " : now < owed ? "FAIL (better: owed " + owed + " → " + now + ") " : "KNOWN ";
        System.out.println(verdict + what + ": " + now + (said.isEmpty() ? "" : ", " + said));
        if (now != owed) failures++;
    }

    /** A motion of `work` and `gpu` a frame at 120 Hz for a second: the refreshes it left with no new frame. */
    static void motionCase(String what, double work, double gpu, boolean swapWaitsGpu) {
        Phone ph = new Phone(120, 3, swapWaitsGpu, 200_000);
        double start = 100, ms = 1000;
        motion(ph, start, ms, steady(work, gpu, start + ms));
        // (from its third refresh: the first frame is asked for as the motion starts, shown two vsyncs on)
        List<Long> miss = missed(ph, Math.round((start + 4 * 8.34) * 1e6), Math.round((start + ms) * 1e6));
        check(what, miss.isEmpty(), miss.size() + " of " + Math.round(ms / 8.333) + " refreshes with no new frame"
                + (miss.isEmpty() ? "" : ", first at vsync " + miss.get(0)) + "; frames drawn " + ph.drawn.size());
    }

    /** Frames' work as a phone's PERF said it (a recorded trace: t, work, present ms a line): each run of frames drawn one
     * after another (under 60 ms apart) replayed as a motion, its frames' work theirs, the GPU's `gpu` each. */
    static void replay(String file, double gpu) throws IOException {
        List<double[]> rows = new ArrayList<>();
        try (BufferedReader r = new BufferedReader(new FileReader(file))) {
            for (String line; (line = r.readLine()) != null; ) {
                String[] p = line.trim().split("\\s+");
                if (p.length >= 3) rows.add(new double[] {Double.parseDouble(p[0]), Double.parseDouble(p[1]), Double.parseDouble(p[2])});
            }
        }
        // runs of frames each under 60 ms after the one before
        int totalRefreshes = 0, totalMissed = 0, cheapMissed = 0, phoneMissed = 0, phoneCheap = 0;
        int i = 0;
        while (i < rows.size()) {
            int j = i + 1;
            while (j < rows.size() && rows.get(j)[0] - rows.get(j - 1)[0] < 60) j++;
            if (j - i >= 10) {
                for (int k = i + 1; k < j; k++) {
                    double d = rows.get(k)[0] - rows.get(k - 1)[0];
                    if (d > 12) {
                        phoneMissed++;
                        if (rows.get(k - 1)[1] + rows.get(k - 1)[2] < 4) phoneCheap++;
                    }
                }
                double[] work = new double[j - i];
                for (int k = i; k < j; k++) work[k - i] = rows.get(k)[1] + rows.get(k)[2];
                double ms = rows.get(j - 1)[0] - rows.get(i)[0];
                Phone ph = new Phone(120, 3, true, 200_000);
                double start = 100;
                motion(ph, start, ms, new App() {
                    @Override public double work(int f, double now) { return work[Math.min(f, work.length - 1)]; }

                    @Override public double gpu(int f, double now) { return gpu; }

                    @Override public boolean more(int f, double now) { return now < start + ms; }
                });
                List<Long> miss = missed(ph, Math.round((start + 4 * 8.34) * 1e6), Math.round((start + ms) * 1e6));
                totalRefreshes += (int) Math.round(ms / 8.333);
                totalMissed += miss.size();
                // of those, the frame drawn before it took under 4 ms
                for (long k : miss) {
                    double before = 0;
                    for (double[] dr : ph.drawn) if (dr[0] * 1e6 < k * ph.period) before = dr[1];
                    if (before < 4) cheapMissed++;
                }
            }
            i = j;
        }
        owed("recorded frames replayed, GPU " + gpu + " ms a frame: refreshes with no new frame after a frame under 4 ms",
                cheapMissed, gpu <= 1 ? 1 : 5, totalMissed + " of " + totalRefreshes + " with none at all (the phone: "
                        + phoneMissed + ", " + phoneCheap + " after one under 4 ms)");
    }

    /** Keys struck into the field every `every` ms (no motion of the app's): the rate said for each key's frame. */
    static void typingCase() {
        Phone ph = new Phone(120, 3, true, 200_000);
        ph.typing = true;
        ph.app = steady(1.0, 1.0, -1);
        ph.main(Math.round(50e6), ph.pacer::typingChanged);
        for (int k = 0; k < 10; k++) ph.type(Math.round((100 + 120 * k) * 1e6));
        ph.runUntil(Math.round(1400e6));
        check("typing: the display's highest rate said while the field is typed into", ph.rate == 120f,
                "rate " + ph.rate + ", said " + ph.rates.size() + " times");
    }

    /**
     * The field focused and the keyboard up over a page with a spinner paced at 30 Hz: typed into only while keys are
     * struck (a burst, FramePacer.TYPING_BURST_NS). Read, the spinner is paced at its own rate; a key struck says the
     * display's highest at once and leaves paced; the keys stopped, the highest is kept its second (as after any motion,
     * no 120 <-> 30 Hz bounce on the spinner's next step), then it goes back to paced though the field keeps the focus;
     * struck again, the highest again.
     */
    static void typingBurstPacedCase() {
        Phone ph = new Phone(120, 3, true, 200_000);
        ph.typing = true;
        ph.app = new App() {
            @Override public double work(int f, double now) { return 1; }

            @Override public double gpu(int f, double now) { return 1; }

            @Override public boolean more(int f, double now) { return false; }

            @Override public float paced(int f, double now) { return 30; }
        };
        ph.main(Math.round(100e6), ph.pacer::wantFrame);
        ph.runUntil(Math.round(450e6));
        float reading = ph.rate;
        boolean readingPaced = ph.pacer.isPacedActive();
        for (int k = 0; k < 3; k++) ph.type(Math.round((500 + 100 * k) * 1e6));
        ph.runUntil(Math.round(750e6));
        float typing = ph.rate;
        boolean typingPaced = ph.pacer.isPacedActive();
        // the last key at 700 ms: the burst over at 1200 ms, the highest kept its second, the spinner paced again after
        ph.runUntil(Math.round(1150e6));
        float burstTail = ph.rate;
        ph.runUntil(Math.round(1500e6));
        float lapsedHeld = ph.rate;
        boolean lapsedHeldPaced = ph.pacer.isPacedActive();
        ph.runUntil(Math.round(2400e6));
        float stopped = ph.rate;
        boolean stoppedPaced = ph.pacer.isPacedActive();
        ph.type(Math.round(2500e6));
        ph.runUntil(Math.round(2510e6));
        float again = ph.rate;
        boolean againPaced = ph.pacer.isPacedActive();
        check("typing burst: the field focused, a page read paced at its own rate", reading == 30f && readingPaced,
                "rate " + reading + ", paced " + readingPaced);
        check("typing burst: a key struck says the highest rate and leaves paced", typing == 120f && !typingPaced,
                "rate " + typing + ", paced " + typingPaced);
        check("typing burst: the highest rate kept within the burst", burstTail == 120f, "rate " + burstTail);
        check("typing burst: the burst lapsed, the highest kept its second (no bounce to paced on the next step)",
                lapsedHeld == 120f && !lapsedHeldPaced, "rate " + lapsedHeld + ", paced " + lapsedHeldPaced);
        check("typing burst: the keys stopped, paced again with the field still focused",
                stopped == 30f && stoppedPaced, "rate " + stopped + ", paced " + stoppedPaced);
        check("typing burst: struck again, the highest rate at once", again == 120f && !againPaced,
                "rate " + again + ", paced " + againPaced);
    }

    /**
     * The field focused and the keyboard up over a still page: a key struck says the display's highest; the keys
     * stopped, the rate is let go (the burst, then a motion's second) though no frame comes, and comes back with a key.
     */
    static void typingBurstIdleCase() {
        Phone ph = new Phone(120, 3, true, 200_000);
        ph.typing = true;
        ph.app = steady(1.0, 1.0, -1);
        ph.type(Math.round(100e6));
        ph.runUntil(Math.round(400e6));
        float typing = ph.rate;
        // 100 ms + 500 ms burst + 1 s kept as after a motion: let go by 1.7 s
        ph.runUntil(Math.round(1800e6));
        float read = ph.rate;
        int vsyncsBefore = ph.vsyncPosts;
        ph.runUntil(Math.round(3000e6));
        int idleVsyncs = ph.vsyncPosts - vsyncsBefore + ph.nextVsync.size();
        ph.type(Math.round(3000e6));
        ph.runUntil(Math.round(3020e6));
        float again = ph.rate;
        check("typing burst, still page: the highest rate while typed into", typing == 120f, "rate " + typing);
        check("typing burst, still page: let go once the keys stopped, the field still focused", read == 0f,
                "rate " + read);
        check("typing burst, still page: nothing watched once let go", idleVsyncs == 0,
                idleVsyncs + " vsyncs or vsync callbacks asked for in 1.2 s idle");
        check("typing burst, still page: struck again, the highest rate", again == 120f, "rate " + again);
    }

    /**
     * A key struck, then the surface made again within the burst (the window resized, the app back from away) and a
     * frame drawn on the new one said at the highest rate for the typing: let go all the same once the keys stopped.
     */
    static void typingBurstSurfaceResetCase() {
        Phone ph = new Phone(120, 3, true, 200_000);
        ph.typing = true;
        ph.app = steady(1.0, 1.0, -1);
        ph.type(Math.round(100e6));
        ph.at(Math.round(200e6), () -> ph.postDrawing(ph.pacer::surfaceReset));
        ph.main(Math.round(220e6), ph.pacer::wantFrame);
        ph.runUntil(Math.round(400e6));
        float typing = ph.rate;
        ph.runUntil(Math.round(3000e6));
        check("typing burst, surface made again: the highest rate on the new surface while typed into", typing == 120f,
                "rate " + typing);
        check("typing burst, surface made again: let go once the keys stopped", ph.rate == 0f,
                "rate " + ph.rate + " 2.9 s after the last key");
    }

    /** Keys the field takes: select all (12) and copy (13) read it alone, not typing; cut (14) and the rest are. */
    static void typingKeyCase() {
        boolean ok = !FramePacer.typingKey(12) && !FramePacer.typingKey(13) && FramePacer.typingKey(14)
                && FramePacer.typingKey(7) && FramePacer.typingKey(60);
        check("typing keys: Ctrl+A (12) and Ctrl+C (13) not typing, Ctrl+X (14), Enter (7) and the rest typing", ok,
                "12=" + FramePacer.typingKey(12) + ", 13=" + FramePacer.typingKey(13) + ", 14=" + FramePacer.typingKey(14));
        // struck with the field open: select all and copy say nothing of the rate, cut says the highest
        Phone ph = new Phone(120, 3, true, 200_000);
        ph.typing = true;
        ph.app = steady(1.0, 1.0, -1);
        for (int code : new int[] {12, 13}) {
            final int c = code;
            ph.main(Math.round((100 + 50 * (code - 12)) * 1e6), () -> {
                if (FramePacer.typingKey(c) && ph.pacer.typed()) ph.postDrawing(ph.pacer::typingChanged);
                ph.pacer.wantFrame();
            });
        }
        ph.runUntil(Math.round(400e6));
        float readOnly = ph.rate;
        ph.main(Math.round(400e6), () -> {
            if (FramePacer.typingKey(14) && ph.pacer.typed()) ph.postDrawing(ph.pacer::typingChanged);
            ph.pacer.wantFrame();
        });
        ph.runUntil(Math.round(450e6));
        check("typing keys: select all and copy leave the rate, cut says the highest", readOnly == 0f && ph.rate == 120f,
                "after 12, 13: " + readOnly + ", after 14: " + ph.rate);
    }

    /** After a motion: the rate kept for a second (the next flick does not climb back to it), then let go. */
    static void rateAfterMotion() {
        Phone ph = new Phone(120, 3, true, 200_000);
        motion(ph, 100, 300, steady(1.0, 1.0, 400));
        float during = ph.rate;
        ph.runUntil(Math.round((400 + 900) * 1e6));
        float soon = ph.rate;
        ph.runUntil(Math.round((400 + 1300) * 1e6));
        check("a motion's rate: the highest while it moves, kept a second after it", during == 120f && soon == 120f,
                "moving " + during + ", 0.9 s after " + soon);
        check("a motion's rate let go 1.3 s after it", ph.rate == 0f, "1.3 s after " + ph.rate);
    }

    /** A spinner whose frames say they need 30 a second (frame_pace.mbt): that rate said, and as many frames drawn. */
    static void pacedCase() {
        Phone ph = new Phone(120, 3, true, 200_000);
        ph.app = new App() {
            @Override public double work(int f, double now) { return 1; }

            @Override public double gpu(int f, double now) { return 1; }

            @Override public boolean more(int f, double now) { return false; }

            @Override public float paced(int f, double now) { return now < 1100 ? 30 : 0; }
        };
        ph.main(Math.round(100e6), ph.pacer::wantFrame);
        ph.runUntil(Math.round(1050e6));
        float during = ph.rate;
        int frames = ph.drawn.size();
        check("a motion paced at 30 Hz: that rate said of the display, about 30 frames a second drawn",
                during == 30f && frames >= 28 && frames <= 30, "rate " + during + ", " + frames + " frames in 0.95 s");
    }

    /** A keyboard step (frameNow) right after a picture-only frame still lays out the app rather than redrawing. */
    static void frameNowAfterPictureCase() {
        Phone ph = new Phone(120, 3, true, 200_000);
        ph.app = steady(1.0, 1.0, -1);
        final boolean[] wantedAfterFrameNow = {false};
        ph.main(Math.round(50e6), () -> {
            ph.pacer.pictureFrame();
            ph.pacer.frameNow();
            wantedAfterFrameNow[0] = ph.pacer.appWanted.get();
        });
        ph.runUntil(Math.round(120e6));
        check("frameNow after pictureFrame sets appWanted and draws an app frame",
                wantedAfterFrameNow[0] && ph.drawn.size() == 1,
                "appWanted=" + wantedAfterFrameNow[0] + ", frames drawn=" + ph.drawn.size());
    }

    /** Keyboard animation pre-warmed with sayRate(true) runs at topRate from before frame 1 and drops after it ends. */
    static void imeWarmupRateCase() {
        Phone ph = new Phone(120, 3, true, 200_000);
        ph.app = steady(1.0, 1.0, -1);
        final float[] rateBeforeFirstFrame = {0f};
        // Pre-warm on drawing thread (MBView.imeMovingStarted) before the first WindowInsetsAnimation.onProgress step
        ph.at(Math.round(50e6), () -> {
            ph.drawingQueue.add(() -> ph.pacer.sayRate(true));
            ph.kickDrawing();
        });
        ph.main(Math.round(60e6), () -> rateBeforeFirstFrame[0] = ph.rate);
        long firstStep = Math.round(60e6);
        for (int k = 0; k < 10; k++) {
            ph.main(firstStep + k * ph.period, ph.pacer::frameNow);
        }
        long afterSteps = firstStep + 10 * ph.period;
        ph.runUntil(afterSteps);
        float rateDuring = ph.rate;
        int framesDuring = ph.drawn.size();
        // Animation ends and keyboard is not shown (typingChanged lets the rate go after a second)
        ph.at(afterSteps + ph.period, () -> {
            ph.typing = false;
            ph.drawingQueue.add(ph.pacer::typingChanged);
            ph.kickDrawing();
        });
        ph.runUntil(afterSteps + Math.round(1300e6));
        check("IME warmup: topRate before frame 1, held across frameNow sequence, released after end",
                rateBeforeFirstFrame[0] == 120f && rateDuring == 120f && framesDuring == 10 && ph.rate == 0f,
                "before=" + rateBeforeFirstFrame[0] + ", during=" + rateDuring
                        + ", frames=" + framesDuring + ", after=" + ph.rate);
    }

    /** IME inset animation + ongoing app animation coalesces CALLBACK_ANIMATION and CALLBACK_INSETS_ANIMATION into 1 frame/vsync. */
    static void imeMovingWithAnimationCoalescesCase() {
        Phone ph = new Phone(120, 3, true, 200_000);
        long firstV = 12;
        long imeSteps = 25;
        long postSteps = 10;
        long endV = firstV + imeSteps + postSteps;
        ph.app = steady(3.0, 3.0, (endV * ph.period) / 1e6 - 0.1);
        ph.main(firstV * ph.period - ph.period / 2, () -> {
            ph.pacer.setImeMoving(true);
            ph.pacer.wantFrame();
        });
        ph.onInsets = () -> {
            long k = ph.now / ph.period;
            if (k >= firstV && k < firstV + imeSteps) {
                ph.pacer.frameNow();
                if (k == firstV + imeSteps - 1) ph.pacer.setImeMoving(false);
            }
        };
        ph.runUntil((endV + 6) * ph.period);
        int imeFrames = 0;
        double imeStartMs = (firstV * ph.period) / 1e6 - 0.1;
        double imeEndMs = ((firstV + imeSteps - 1) * ph.period) / 1e6 + 0.1;
        for (double[] d : ph.drawn) {
            if (d[0] >= imeStartMs && d[0] <= imeEndMs) imeFrames++;
        }
        List<Long> miss = missed(ph, (firstV + 2) * ph.period - 1, (endV + 1) * ph.period);
        check("IME moving with animation coalesces to 1 frame/vsync with 0 missed refreshes",
                miss.isEmpty() && imeFrames == imeSteps,
                "imeFrames=" + imeFrames + "/" + imeSteps + ", missed=" + miss.size()
                        + (miss.isEmpty() ? "" : " (first=" + miss.get(0) + ")") + ", totalDrawn=" + ph.drawn.size());
    }

    /** When imeMoving is true but some vsyncs emit no onProgress, flushDeferredVsync falls back with 0 missed refreshes. */
    static void imeMovingWithoutProgressFallsBackCase() {
        Phone ph = new Phone(120, 3, true, 200_000);
        long firstV = 12;
        long steps = 25;
        long endV = firstV + steps;
        ph.app = steady(3.0, 3.0, (endV * ph.period) / 1e6 - 0.1);
        ph.main(firstV * ph.period - ph.period / 2, () -> {
            ph.pacer.setImeMoving(true);
            ph.pacer.wantFrame();
        });
        ph.onInsets = () -> {
            long k = ph.now / ph.period;
            if (k >= firstV && k < endV && (k % 2 == 0)) {
                ph.pacer.frameNow();
            }
            if (k == endV - 1) ph.pacer.setImeMoving(false);
        };
        ph.runUntil((endV + 6) * ph.period);
        List<Long> miss = missed(ph, (firstV + 2) * ph.period - 1, (endV + 1) * ph.period);
        check("IME moving without onProgress on some vsyncs falls back with 0 missed refreshes",
                miss.isEmpty() && ph.drawn.size() == steps + 1,
                "drawn=" + ph.drawn.size() + "/" + (steps + 1) + ", missed=" + miss.size()
                        + (miss.isEmpty() ? "" : " (first=" + miss.get(0) + ")"));
    }

    /** frameNow when a postVsync is already pending does not clear wanted and does not duplicate next vsync callback. */
    static void frameNowDoesNotDuplicatePendingVsyncCase() {
        Phone ph = new Phone(120, 3, true, 200_000);
        long nextV = 12;
        // Return more=true on frame 0 (drawn by frameNow), false on frame 1 (drawn by vsync #12)
        ph.app = new App() {
            @Override public double work(int f, double now) { return 1.0; }

            @Override public double gpu(int f, double now) { return 1.0; }

            @Override public boolean more(int f, double now) { return f == 0; }
        };
        final int[] postsBeforeNextVsync = {0};
        final int[] callbacksAtNextVsync = {0};
        ph.main(11 * ph.period + 1_000_000, ph.pacer::wantFrame);
        ph.main(11 * ph.period + 2_000_000, ph.pacer::frameNow);
        ph.at(nextV * ph.period - 1, () -> {
            postsBeforeNextVsync[0] = ph.vsyncPosts;
            callbacksAtNextVsync[0] = ph.nextVsync.size();
        });
        ph.runUntil((nextV + 4) * ph.period);
        check("frameNow with pending postVsync does not duplicate next vsync callback",
                postsBeforeNextVsync[0] == 1 && callbacksAtNextVsync[0] == 1 && ph.drawn.size() == 2,
                "postsBefore=" + postsBeforeNextVsync[0] + ", cbsAtNextVsync=" + callbacksAtNextVsync[0]
                        + ", drawn=" + ph.drawn.size());
    }

    /** Pure keyboard slide (more=false) keeps preferred timeline armed through a >8.33ms step and transition into more=true. */
    static void imeMovingPureSlideKeepsTimelineCase() {
        Phone ph = new Phone(120, 3, true, 200_000);
        long firstV = 12;
        long totalSteps = 20;
        long endV = firstV + totalSteps;
        ph.app = new App() {
            @Override public double work(int f, double now) { return f == 4 ? 5.0 : 2.0; }

            @Override public double gpu(int f, double now) { return f == 4 ? 4.5 : 2.0; }

            @Override public boolean more(int f, double now) { return f >= 10 && f < totalSteps - 1; }
        };
        ph.main(firstV * ph.period - ph.period / 2, () -> ph.pacer.setImeMoving(true));
        ph.onInsets = () -> {
            long k = ph.now / ph.period;
            if (k >= firstV && k < endV) {
                ph.pacer.frameNow();
                if (k == endV - 1) ph.pacer.setImeMoving(false);
            }
        };
        ph.runUntil((endV + 6) * ph.period);
        List<Long> miss = missed(ph, (firstV + 2) * ph.period - 1, (endV + 1) * ph.period);
        check("IME pure slide keeps timeline across >8.33ms frame and transition to more=true with 0 missed refreshes",
                miss.isEmpty() && ph.drawn.size() == totalSteps,
                "drawn=" + ph.drawn.size() + "/" + totalSteps + ", missed=" + miss.size()
                        + (miss.isEmpty() ? "" : " (first=" + miss.get(0) + ")"));
    }

    /** 0. Idle external frames (words coming in every 500 ms, more=false, paced=0) must say no rate (Opus B1). */
    static void idleExternalFramesSayNoRateCase() {
        Phone ph = new Phone(120, 3, true, 200_000);
        ph.app = steady(1.0, 1.0, -1);
        for (int k = 0; k < 10; k++) {
            ph.main(Math.round((100 + 500L * k) * 1e6), ph.pacer::wantFrame);
        }
        ph.runUntil(Math.round(5200e6));
        check("idle external frames (words coming in every 500 ms) say no rate",
                ph.rates.isEmpty() && ph.rate == 0f && ph.drawn.size() == 10,
                "rates=" + ph.rates.size() + ", rate=" + ph.rate + ", drawn=" + ph.drawn.size());
    }

    /** 1. Pure 20 Hz paced on a fixed 120 Hz screen: stays stably at 20 Hz with no 20<->120 ping-pong. */
    static void paced20FixedScreenCase() {
        Phone ph = new Phone(120, 3, true, 200_000);
        ph.app = new App() {
            @Override public double work(int f, double now) { return 1.0; }
            @Override public double gpu(int f, double now) { return 1.0; }
            @Override public boolean more(int f, double now) { return false; }
            @Override public float paced(int f, double now) { return now < 1200 ? 20f : 0f; }
        };
        ph.main(Math.round(100e6), ph.pacer::wantPacedFrame);
        ph.runUntil(Math.round(1150e6));
        int rateChangesAfterFirst = 0;
        for (int i = 1; i < ph.rates.size(); i++) {
            if (ph.rates.get(i)[1] != ph.rates.get(i - 1)[1]) rateChangesAfterFirst++;
        }
        check("fixed 120 Hz screen pure 20 Hz paced holds 20 Hz with no ping-pong",
                ph.rate == 20f && rateChangesAfterFirst == 0 && ph.drawn.size() >= 19 && ph.drawn.size() <= 23,
                "rate=" + ph.rate + ", rateChanges=" + rateChangesAfterFirst + ", frames=" + ph.drawn.size());
    }

    /** 2. Pure 20 Hz paced on an LTPO screen whose vsync cadence switches to 50 ms: stays at 20 Hz (~20 fps, not 10 fps). */
    static void paced20LtpoScreenCase() {
        Phone ph = new Phone(120, 3, true, 200_000);
        ph.ltpo = true;
        ph.app = new App() {
            @Override public double work(int f, double now) { return 1.0; }
            @Override public double gpu(int f, double now) { return 1.0; }
            @Override public boolean more(int f, double now) { return false; }
            @Override public float paced(int f, double now) { return now < 1200 ? 20f : 0f; }
        };
        ph.main(Math.round(100e6), ph.pacer::wantPacedFrame);
        ph.runUntil(Math.round(1150e6));
        int rateChangesAfterFirst = 0;
        for (int i = 1; i < ph.rates.size(); i++) {
            if (ph.rates.get(i)[1] != ph.rates.get(i - 1)[1]) rateChangesAfterFirst++;
        }
        check("LTPO screen (50ms vsync) pure 20 Hz paced holds 20 Hz and delivers ~20 fps (no 10 fps halving)",
                ph.rate == 20f && ph.pacer.framePeriod == 50_000_000L && rateChangesAfterFirst == 0
                        && ph.drawn.size() >= 19 && ph.drawn.size() <= 22,
                "rate=" + ph.rate + ", framePeriod=" + ph.pacer.framePeriod + ", rateChanges=" + rateChangesAfterFirst
                        + ", frames=" + ph.drawn.size());
    }

    /** Deliver one requested frame on a chosen vsync, with the display period reported by the fixture. */
    static FramePacer.Begun pacedBeat(Phone ph, long at, boolean external, float paced, boolean more) {
        if (external) ph.pacer.wantFrame();
        else ph.pacer.wantPacedFrame();
        ph.pacer.vsyncCame(at, at + ph.pacer.framePeriod);
        FramePacer.Taken taken = ph.pacer.takeRender();
        FramePacer.Begun frame = ph.pacer.begin(taken.vsyncAt, at + ph.wake, taken.external);
        ph.pacer.ended(more, false, frame.following, paced, frame.externalDemand);
        return frame;
    }

    static void isolatedPacedUpdatesCase(boolean ltpo) {
        Phone ph = new Phone(120, 3, true, 200_000);
        ph.ltpo = ltpo;
        boolean timing = true;
        long at = 0;
        for (int beat = 1; beat <= 40; beat++) {
            at = beat * 100_000_000L;
            // Alternate external frames 83.3 and 100 ms after the preceding spinner frame.
            if (beat % 8 == 3) at += 2 * ph.period;
            boolean external = beat % 4 == 0;
            FramePacer.Begun frame = pacedBeat(ph, at, external, 12f, false);
            if (external) timing &= frame.externalDemand && frame.following == ltpo;
        }
        check("isolated updates every 400 ms keep 12 Hz (LTPO=" + ltpo + ")",
                timing && ph.rates.size() == 1 && ph.rate == 12f,
                "setRate calls=" + ph.rates.size() + ", final Hz=" + ph.rate);

        pacedBeat(ph, at + 100_000_000L, false, 12f, false);
        int beforeExit = ph.rates.size();
        pacedBeat(ph, at + 200_000_000L, true, 0f, false);
        check("paced exit on isolated update goes straight to zero (LTPO=" + ltpo + ")",
                ph.rates.size() == beforeExit + 1 && ph.rate == 0f, "rate=" + ph.rate);
    }

    /** 3. External 120 Hz wantFrame burst during 20 Hz paced lifts on frame 1 (both blocking & mailbox models + negative controls). */
    static void pacedExternalBurstLiftsCase() {
        // (a) Blocking model (mailboxDrops=false): swapWaitMaxNs <= period (control pinned at 20 Hz exceeds period).
        Phone phBlock = new Phone(120, 3, true, 200_000);
        phBlock.mailboxDrops = false;
        final boolean[] seenFirstExternal = {false};
        final float[] firstExternalRate = {0f};
        phBlock.onFrameEnded = (ext, r) -> {
            if (ext && !seenFirstExternal[0]) {
                seenFirstExternal[0] = true;
                firstExternalRate[0] = r;
            }
        };
        phBlock.app = new App() {
            @Override public double work(int f, double now) { return 1.5; }
            @Override public double gpu(int f, double now) { return 1.5; }
            @Override public boolean more(int f, double now) { return false; }
            @Override public float paced(int f, double now) { return 20f; }
        };
        phBlock.main(Math.round(100e6), phBlock.pacer::wantPacedFrame);
        phBlock.runUntil(Math.round(350e6));
        float beforeBlock = phBlock.rate;
        phBlock.swapWaitMaxNs = 0;
        long burstStart = Math.round(360e6);
        for (int k = 0; k < 15; k++) phBlock.main(burstStart + k * phBlock.period, phBlock.pacer::wantFrame);
        phBlock.runUntil(burstStart + 15 * phBlock.period + phBlock.period / 2);

        // Negative control (blocking, pinned at 20 Hz): proves swapWaitMaxNs > period without lift.
        Phone ctrlBlock = new Phone(120, 3, true, 200_000);
        ctrlBlock.mailboxDrops = false;
        ctrlBlock.pinRate = 20f;
        ctrlBlock.app = phBlock.app;
        ctrlBlock.main(Math.round(100e6), ctrlBlock.pacer::wantPacedFrame);
        ctrlBlock.runUntil(Math.round(350e6));
        ctrlBlock.swapWaitMaxNs = 0;
        for (int k = 0; k < 15; k++) ctrlBlock.main(burstStart + k * ctrlBlock.period, ctrlBlock.pacer::wantFrame);
        ctrlBlock.runUntil(burstStart + 15 * ctrlBlock.period + ctrlBlock.period / 2);

        // (b) Mailbox overwrite model (mailboxDrops=true): swapDrops == 0 (control pinned at 20 Hz drops > 0).
        Phone phMail = new Phone(120, 3, true, 200_000);
        phMail.mailboxDrops = true;
        phMail.app = phBlock.app;
        phMail.main(Math.round(100e6), phMail.pacer::wantPacedFrame);
        phMail.runUntil(Math.round(350e6));
        phMail.swapDrops = 0;
        for (int k = 0; k < 15; k++) phMail.main(burstStart + k * phMail.period, phMail.pacer::wantFrame);
        phMail.runUntil(burstStart + 15 * phMail.period + phMail.period / 2);

        Phone ctrlMail = new Phone(120, 3, true, 200_000);
        ctrlMail.mailboxDrops = true;
        ctrlMail.pinRate = 20f;
        ctrlMail.app = phBlock.app;
        ctrlMail.main(Math.round(100e6), ctrlMail.pacer::wantPacedFrame);
        ctrlMail.runUntil(Math.round(350e6));
        ctrlMail.swapDrops = 0;
        for (int k = 0; k < 15; k++) ctrlMail.main(burstStart + k * ctrlMail.period, ctrlMail.pacer::wantFrame);
        ctrlMail.runUntil(burstStart + 15 * ctrlMail.period + ctrlMail.period / 2);

        check("external wantFrame burst lifts on frame 1 (blocking wait<=period, mailbox drops=0, controls fail)",
                beforeBlock == 20f && seenFirstExternal[0] && firstExternalRate[0] == 120f && phBlock.rate == 120f
                        && phBlock.swapWaitMaxNs <= phBlock.period && ctrlBlock.swapWaitMaxNs > ctrlBlock.period
                        && phMail.swapDrops == 0 && ctrlMail.swapDrops > 0,
                "firstExtRate=" + firstExternalRate[0] + ", blockWaitMs=" + (phBlock.swapWaitMaxNs / 1e6)
                        + " (ctrl=" + (ctrlBlock.swapWaitMaxNs / 1e6) + "), mailDrops=" + phMail.swapDrops
                        + " (ctrl=" + ctrlMail.swapDrops + ")");

        for (boolean ltpo : new boolean[] {false, true}) {
            Phone staggered = new Phone(120, 3, true, 200_000);
            staggered.app = phBlock.app;
            staggered.ltpo = ltpo;
            staggered.mailboxDrops = true;
            List<Float> externalRates = new ArrayList<>();
            List<Long> externalVsyncs = new ArrayList<>();
            staggered.onFrameEnded = (ext, rate) -> {
                if (!ext) return;
                externalRates.add(rate);
                externalVsyncs.add(staggered.lastVsyncAt);
                // The next request cannot be pending when the first frame votes.
                if (externalRates.size() == 1) staggered.main(staggered.now + 1_000_000L, staggered.pacer::wantFrame);
            };
            staggered.main(100_000_000L, staggered.pacer::wantPacedFrame);
            staggered.main(burstStart, staggered.pacer::wantFrame);
            staggered.runUntil(burstStart + 120_000_000L);
            long interval = externalVsyncs.size() == 2 ? externalVsyncs.get(1) - externalVsyncs.get(0) : 0;
            // (at 120 Hz fixed the first request lands while the paced frame of that vsync is drawn: that frame says the
            // highest for it already, and the external frame after keeps it, no 120 -> 20 -> 120 bounce)
            boolean liftedBefore = false, bounced = false;
            for (double[] r : staggered.rates) {
                if (r[1] == 120f && r[0] >= burstStart && externalVsyncs.size() > 0 && r[0] < externalVsyncs.get(0)) {
                    liftedBefore = true;
                }
            }
            boolean seenHigh = false;
            for (double[] r : staggered.rates) {
                if (r[1] == 120f) seenHigh = true;
                else if (seenHigh) bounced = true;
            }
            check("unqueued external requests lift on the second adjacent frame (LTPO=" + ltpo + ")",
                    interval == (ltpo ? 50_000_000L : staggered.period) && !bounced
                            && (externalRates.get(0) == 20f || (!ltpo && liftedBefore)) && externalRates.get(1) == 120f,
                    "rates=" + externalRates + ", intervalNs=" + interval + ", liftedBefore=" + liftedBefore
                            + ", bounced=" + bounced);
        }
    }

    /**
     * 4. glSettling() lifts 20 Hz immediately before the next paced frame; the highest rate is then kept its full second
     * after the settle ends (no 120 <-> 20 Hz bounce on the spinner's next step), paced 20 Hz again after it; a settle
     * of >1.5 s without app frames holds it, released after the end.
     */
    static void pacedNonPacedActiveLiftsCase() {
        Phone ph = new Phone(120, 3, true, 200_000);
        ph.app = new App() {
            @Override public double work(int f, double now) { return 1.0; }
            @Override public double gpu(int f, double now) { return 1.0; }
            @Override public boolean more(int f, double now) { return false; }
            @Override public float paced(int f, double now) { return now < 2700 ? 20f : 0f; }
        };
        ph.main(Math.round(100e6), ph.pacer::wantPacedFrame);
        ph.runUntil(Math.round(305e6));
        boolean pacedBefore = ph.rate == 20f && ph.pacer.isPacedActive();
        // Start GL settle at 310ms; assert immediate lift at 315ms BEFORE next ~350ms paced frame!
        ph.at(Math.round(310e6), () -> {
            ph.glSettling = true;
            ph.postDrawing(ph.pacer::recheckRate);
        });
        ph.runUntil(Math.round(315e6));
        boolean liftedImmediately = ph.rate == 120f && !ph.pacer.isPacedActive();
        ph.runUntil(Math.round(580e6));
        boolean stayedHighDuringSettle = ph.rate == 120f && !ph.pacer.isPacedActive();
        for (double[] r : ph.rates) {
            if (r[0] >= 315e6 && r[0] <= 580e6 && r[1] == 20f) stayedHighDuringSettle = false;
        }
        // End GL settle at 585ms: the spinner's next steps (~600, ~650ms) keep 120 Hz (the settle's second running).
        ph.at(Math.round(585e6), () -> ph.glSettling = false);
        ph.runUntil(Math.round(660e6));
        boolean heldAfterSettle = ph.rate == 120f && !ph.pacer.isPacedActive();
        // A second after the settle ended: released, the spinner's next step paced 20 Hz again (not held at 120 for good).
        ph.runUntil(Math.round(1700e6));
        boolean resumedPaced = ph.rate == 20f && ph.pacer.isPacedActive();
        long early = 0;
        for (double[] r : ph.rates) {
            if (r[0] > 585e6 && r[0] < 1500e6) early++;
        }
        boolean noEarlyBounce = early == 0;
        // Sustained glSettling (>1.5s with NO app frames once the spinner stops at 2.7 s): stillFor must NOT drop early
        ph.at(Math.round(1710e6), () -> {
            ph.glSettling = true;
            ph.postDrawing(ph.pacer::recheckRate);
        });
        ph.runUntil(Math.round(4300e6));
        boolean heldOver1500ms = ph.rate == 120f;
        ph.at(Math.round(4310e6), () -> ph.glSettling = false);
        ph.runUntil(Math.round(5600e6));
        boolean releasedAfterEnd = ph.rate == 0f;
        check("glSettling lifts immediately, keeps 120 Hz its second after the settle, restores 20 Hz, holds >1.5s, releases",
                pacedBefore && liftedImmediately && stayedHighDuringSettle && heldAfterSettle && noEarlyBounce
                        && resumedPaced && heldOver1500ms && releasedAfterEnd,
                "before=" + pacedBefore + ", immediate=" + liftedImmediately + ", highDuring=" + stayedHighDuringSettle
                        + ", heldAfter=" + heldAfterSettle + ", noEarlyBounce=" + noEarlyBounce + " (" + early + ")"
                        + ", resumed=" + resumedPaced + ", held1.5s=" + heldOver1500ms + ", released=" + releasedAfterEnd);
    }

    /**
     * 4c. A stream's page (real phone, 2026-12: 1,211 setFrameRate in 78 s, 28 display mode changes): a 20 Hz spinner
     * runs on while the page settles (glSettling) or moves a little (an update coming in) every 200 ms for 30 ms. The
     * highest rate is kept for the whole stream, not bounced 120 <-> 20 Hz on every burst; a second after the last burst
     * the spinner is paced 20 Hz again.
     */
    static void streamingBurstsKeepHighRateCase() {
        for (int kind = 0; kind < 2; kind++) {
            for (boolean ltpo : new boolean[] {false, true}) {
                final boolean settle = kind == 0;
                Phone ph = new Phone(120, 3, true, 200_000);
                ph.ltpo = ltpo;
                final double first = 300, last = 2800;
                ph.app = new App() {
                    @Override public double work(int f, double now) { return 1.0; }
                    @Override public double gpu(int f, double now) { return 1.0; }
                    @Override public boolean more(int f, double now) {
                        return !settle && now >= first && now < last && (now - first) % 200 < 30;
                    }
                    @Override public float paced(int f, double now) { return 20f; }
                };
                ph.main(Math.round(100e6), ph.pacer::wantPacedFrame);
                double lastBurst = first;
                for (double t = first; t < last; t += 200) {
                    lastBurst = t;
                    long at = Math.round(t * 1e6);
                    if (settle) {
                        ph.at(at, () -> {
                            ph.glSettling = true;
                            ph.postDrawing(ph.pacer::recheckRate);
                        });
                        ph.at(at + 30_000_000L, () -> ph.glSettling = false);
                    } else {
                        ph.main(at, ph.pacer::wantFrame);
                    }
                }
                ph.runUntil(Math.round(first * 1e6) - 1);
                boolean pacedBefore = ph.rate == 20f && ph.pacer.isPacedActive();
                ph.runUntil(Math.round(last * 1e6));
                double lifted = -1;
                int drops = 0, calls = ph.rates.size();
                for (double[] r : ph.rates) {
                    if (r[1] == 120f && lifted < 0) lifted = r[0];
                    if (lifted >= 0 && r[1] != 120f) drops++;
                }
                boolean heldThrough = ph.rate == 120f && lifted >= 0 && lifted < (first + 60) * 1e6 && drops == 0
                        && calls <= 2;
                // the bursts stop (the last at 2.7 s, over at 2.73 s): 120 Hz kept its second, nothing said before it ran
                // out (no early 0), then the spinner paced 20 Hz again (straight, or through 0 for the step's 50 ms)
                long lastBurstEnd = Math.round((lastBurst + 30) * 1e6);
                ph.runUntil(lastBurstEnd + 1_200_000_000L);
                StringBuilder tail = new StringBuilder();
                double back = -1, firstTail = -1;
                int beforeTail = 0;
                for (double[] r : ph.rates) {
                    if (r[0] <= lastBurstEnd) {
                        beforeTail++;
                        continue;
                    }
                    if (firstTail < 0) firstTail = r[0];
                    if (r[1] == 20f && back < 0) back = r[0];
                    tail.append(r[1]).append(' ');
                }
                String t = tail.toString().trim();
                boolean pacedAfter = ph.rate == 20f && ph.pacer.isPacedActive() && beforeTail == calls
                        && firstTail >= lastBurstEnd + 950e6 && (t.equals("20.0") || t.equals("0.0 20.0"))
                        && back - firstTail <= 60e6;
                check("streaming " + (settle ? "glSettling" : "motion") + " bursts every 200 ms over a 20 Hz spinner keep 120 Hz"
                                + " (no 120<->20 bounce), paced 20 Hz a second after (LTPO=" + ltpo + ")",
                        pacedBefore && heldThrough && pacedAfter,
                        "before=" + pacedBefore + ", setRate calls=" + calls + ", drops=" + drops + ", liftedMs="
                                + (lifted / 1e6) + ", tail=[" + t + "] from " + ((firstTail - lastBurstEnd) / 1e6)
                                + " ms after the last burst, 20 Hz at " + ((back - lastBurstEnd) / 1e6) + " ms"
                                + ", rate=" + ph.rate);
            }
        }
    }

    /**
     * 4d. Paced steps asked for on every vsync the display gives (a 60 Hz paced motion on a 60 Hz display whose highest
     * is 120, a 20 Hz spinner on a 20 Hz one): a frame is asked for whenever the countdown runs out, and that frame moves
     * nothing. The countdown runs out all the same, straight to the paced rate (no 0 between); a frame that moves on
     * that very vsync keeps the highest instead (never let go to 0 under a motion).
     */
    static void pacedEveryVsyncCountdownRunsOutCase() {
        for (int hz : new int[] {60, 20}) {
            long switchAt = -1;
            for (int variant = 0; variant < 3; variant++) {
                final boolean moveAtBoundary = variant == 1, failAtBoundary = variant == 2;
                Phone ph = new Phone(hz, 3, true, 200_000);
                ph.pacer.topRate = 120f;
                final float pacedRate = hz;
                // (the one frame that went to the paced rate before, now moving: the frame the run-out second waits for)
                final double moveFrom = (switchAt - 0.8 * ph.period) / 1e6, moveTo = switchAt / 1e6 + 0.1;
                final boolean move = moveAtBoundary;
                final int[] moving = {0};
                // (variant 2: that frame's paced rate fails to be said once, and no app frame comes after it)
                final boolean[] failing = {false}, stopped = {false};
                ph.app = new App() {
                    @Override public double work(int f, double now) { return 1.0; }
                    @Override public double gpu(int f, double now) { return 1.0; }
                    @Override public boolean more(int f, double now) {
                        boolean m = move && now >= moveFrom && now < moveTo;
                        if (m) moving[0]++;
                        return m;
                    }
                    @Override public float paced(int f, double now) {
                        if (failAtBoundary && !failing[0] && now >= moveFrom && now < moveTo) {
                            failing[0] = true;
                            ph.failNextSetRate = 1;
                        }
                        return stopped[0] ? 0f : pacedRate;
                    }
                };
                ph.onFrameEnded = (ext, rate) -> {
                    if (failing[0] && !stopped[0]) {
                        stopped[0] = true;
                        ph.pacer.clearWake();
                    }
                };
                ph.main(Math.round(100e6), ph.pacer::wantPacedFrame);
                ph.at(Math.round(400e6), () -> {
                    ph.glSettling = true;
                    ph.postDrawing(ph.pacer::recheckRate);
                });
                ph.at(Math.round(500e6), () -> ph.glSettling = false);
                ph.runUntil(Math.round(15_000e6));
                StringBuilder seq = new StringBuilder();
                long down = -1, lift = -1;
                boolean zero = false;
                for (double[] r : ph.rates) {
                    if (r[1] == 0f) zero = true;
                    seq.append(r[1]).append(' ');
                    if (r[1] == 120f && lift < 0) lift = Math.round(r[0]);
                    if (lift >= 0 && r[1] != 120f && down < 0) down = Math.round(r[0]);
                }
                String s = seq.toString().trim();
                // the countdown: the highest rate's worth of vsyncs (120) at the display's own, from the settle's end
                long due = 500_000_000L + 120L * ph.period;
                if (variant == 0) {
                    switchAt = down;
                    check("paced steps asked for on every vsync (" + hz + " Hz display, highest 120): the second runs out"
                                    + " straight to " + hz + " Hz",
                            s.equals(pacedRate + " 120.0 " + pacedRate) && ph.rate == pacedRate && ph.pacer.isPacedActive()
                                    && down >= due - 2 * ph.period && down <= due + 3 * ph.period,
                            "rates=[" + s + "], down at " + (down / 1e6) + " ms (due " + (due / 1e6) + "), frames "
                                    + ph.drawn.size());
                } else if (failAtBoundary) {
                    check("paced steps asked for on every vsync (" + hz + " Hz display): the paced rate failing to be said as"
                                    + " the second runs out, no frame after, lets go to 0 at the next vsyncs",
                            failing[0] && ph.failNextSetRate == 0 && s.equals(pacedRate + " 120.0 0.0") && ph.rate == 0f
                                    && down >= switchAt && down <= switchAt + 3 * ph.period,
                            "rates=[" + s + "], failed at " + (switchAt / 1e6) + " ms, down at " + (down / 1e6) + " ms");
                } else {
                    check("paced steps asked for on every vsync (" + hz + " Hz display): a motion on the vsync the second"
                                    + " runs out keeps the highest, then paced " + hz + " Hz a second after it",
                            moving[0] == 1 && !zero && down >= switchAt + 119L * ph.period
                                    && s.equals(pacedRate + " 120.0 " + pacedRate) && ph.rate == pacedRate,
                            "rates=[" + s + "], moving frames " + moving[0] + " at " + (switchAt / 1e6) + " ms, down at "
                                    + (down / 1e6) + " ms");
                }
            }
        }
    }

    /** 4b. Opus B1 regression: normal swipe rate releases to 0 after 1s even while a native WebView/video has pictureActive=true. */
    static void motionRateReleasesWithNativeViewAnimatingCase() {
        Phone ph = new Phone(120, 3, true, 200_000);
        ph.app = steady(1.0, 1.0, 400);
        ph.main(Math.round(100e6), ph.pacer::wantFrame);
        ph.at(Math.round(300e6), () -> ph.pictureActive = true);
        ph.runUntil(Math.round(3000e6));
        check("normal motion rate releases to 0 after 1 s even while pictureActive stays true",
                ph.rate == 0f, "rate at 3000ms=" + ph.rate);
    }

    /** 5. Stopping 20 Hz paced drops directly to 0 (fixed 120 Hz & LTPO) and retries if setRate(0) fails once. */
    static void pacedStopExitsLowRateCase() {
        for (boolean ltpo : new boolean[] {false, true}) {
            Phone ph = new Phone(120, 3, true, 200_000);
            ph.ltpo = ltpo;
            ph.app = new App() {
                @Override public double work(int f, double now) { return 1.0; }
                @Override public double gpu(int f, double now) { return 1.0; }
                @Override public boolean more(int f, double now) { return false; }
                @Override public float paced(int f, double now) { return now < 400 ? 20f : 0f; }
            };
            ph.main(Math.round(100e6), ph.pacer::wantPacedFrame);
            ph.runUntil(Math.round(350e6));
            float during = ph.rate;
            // Fail the final setRate(0) once on the stopping frame (no further app frames): retryRelease must recover!
            ph.failNextSetRate = 1;
            ph.runUntil(Math.round(430e6));
            int framesAtStop = ph.drawn.size();
            ph.runUntil(Math.round(600e6));
            float rightAfterStop = ph.rate;
            boolean noExtraAppFrames = ph.drawn.size() == framesAtStop;
            boolean ever120 = false;
            for (double[] r : ph.rates) if (r[1] == 120f) ever120 = true;
            check("stopping 20 Hz paced (" + (ltpo ? "LTPO" : "fixed 120 Hz") + ") retries failed setRate(0) and drops to 0 without 120 Hz",
                    during == 20f && rightAfterStop == 0f && noExtraAppFrames && !ever120,
                    "during=" + during + ", afterStop=" + rightAfterStop + ", noExtra=" + noExtraAppFrames + ", ever120=" + ever120);
        }
    }

    /** 6. surfaceReset() invalidates old stillFor (both with new motion and with moved unchanged). */
    static void surfaceResetInvalidatesStillForCase() {
        Phone ph = new Phone(120, 3, true, 200_000);
        ph.app = new App() {
            @Override public double work(int f, double now) { return 1.0; }
            @Override public double gpu(int f, double now) { return 1.0; }
            @Override public boolean more(int f, double now) {
                return now < 250 || (now >= 500 && now < 700);
            }
        };
        // Motion 1 ends at 250 ms -> old stillFor would expire around ~1250 ms
        ph.main(Math.round(100e6), ph.pacer::wantFrame);
        ph.runUntil(Math.round(350e6));
        int ratesBeforeReset = ph.rates.size();
        // Destroy old surface and create a new one at 400 ms; start Motion 2 (500..700 ms)
        ph.at(Math.round(400e6), () -> ph.postDrawing(() -> {
            ph.pacer.surfaceReset();
            ph.pacer.sayRate(true);
        }));
        ph.runUntil(Math.round(420e6));
        boolean reVoted120 = ph.rates.size() > ratesBeforeReset && ph.rates.get(ph.rates.size() - 1)[1] == 120f;
        ph.main(Math.round(500e6), ph.pacer::wantFrame);
        // At 1450 ms (past old Surface's ~1250 ms expiry, before new Surface's ~1700 ms expiry), rate must stay 120
        ph.runUntil(Math.round(1450e6));
        boolean survivedOldStillFor = ph.rate == 120f;
        // At 1900 ms (past new Surface's ~1700 ms expiry), new stillFor must release to 0
        ph.runUntil(Math.round(1900e6));
        boolean releasedByNewStillFor = ph.rate == 0f;

        // Isolated gen != surfaceGen test: after surfaceReset(), only re-vote sayRate(true) with NO new motion (moved unchanged)
        Phone ph2 = new Phone(120, 3, true, 200_000);
        ph2.app = steady(1.0, 1.0, 250);
        ph2.main(Math.round(100e6), ph2.pacer::wantFrame);
        ph2.runUntil(Math.round(350e6));
        ph2.at(Math.round(400e6), () -> ph2.postDrawing(() -> {
            ph2.pacer.surfaceReset();
            ph2.pacer.sayRate(true);
        }));
        ph2.runUntil(Math.round(1600e6));
        boolean genGuardHeldWithoutNewMotion = ph2.rate == 120f;

        check("surfaceReset invalidates old stillFor (with and without new motion) while new stillFor releases normally",
                reVoted120 && survivedOldStillFor && releasedByNewStillFor && genGuardHeldWithoutNewMotion,
                "reVoted120=" + reVoted120 + ", at1450=" + survivedOldStillFor + ", at1900=" + ph.rate
                        + ", genGuardNoMotion=" + genGuardHeldWithoutNewMotion);
    }

    /** Rates said (successful Platform.setRate calls) from {@code from} on, as a string for the failure message. */
    static String ratesFrom(Phone ph, int from) {
        StringBuilder b = new StringBuilder("[");
        for (int i = from; i < ph.rates.size(); i++) b.append(i > from ? ", " : "").append(ph.rates.get(i)[1]);
        return b.append("]").toString();
    }

    /**
     * displayChanged() run on {@code ph}'s drawing thread at {@code t} (as MBView posts it), and what it said there and then:
     * {rates said by it, the rate said after it, paced after it (1/0)}, read before any frame after it runs.
     */
    static double[] displayChangedAt(Phone ph, long t, Runnable before) {
        double[] got = {-1, -1, -1};
        ph.at(t, () -> {
            if (before != null) before.run();
            ph.postDrawing(() -> {
                int n = ph.rates.size();
                ph.pacer.displayChanged();
                got[0] = ph.rates.size() - n;
                got[1] = ph.pacer.rateSaid();
                got[2] = ph.pacer.isPacedActive() ? 1 : 0;
            });
        });
        ph.runUntil(t + Math.round(40e6));
        return got;
    }

    /**
     * 6b. displayChanged() (a fold or unfold, another display, the phone turned, the surface kept) says the rate again:
     * not cut short by the rate said being the same, at the display's highest as it is now, a failed attempt not taken
     * as said and made good by the next frame, nothing said when nothing was, a paced rate said again as paced, the
     * motion's countdown kept (unlike surfaceReset); and only a display, mode size or rotation change counts as one.
     */
    static void displayChangedRevotesCase() {
        // (1) 120 Hz said during a motion, the display changed to another 120 Hz one: setRate(120) goes to the surface again.
        Phone a = new Phone(120, 3, true, 200_000);
        a.app = steady(1.0, 1.0, 2000);
        a.main(Math.round(100e6), a.pacer::wantFrame);
        a.runUntil(Math.round(300e6));
        int aBefore = a.rates.size();
        double[] aGot = displayChangedAt(a, Math.round(300e6) + 1, null);
        check("displayChanged during a 120 Hz motion says setRate(120) again (not short-circuited)",
                aGot[0] == 1 && aGot[1] == 120f && a.rates.get(aBefore)[1] == 120f && a.rate == 120f,
                "said=" + aGot[0] + ", rateSaid=" + aGot[1] + ", rates=" + ratesFrom(a, aBefore));

        // (2) The new display's highest differs: 120 -> 60 and 60 -> 120, the new highest said (in a motion and in its
        // countdown, no frame coming).
        boolean topFollowed = true;
        String topSaid = "";
        for (double untilMs : new double[] {2000, 250}) {
            for (float[] hz : new float[][] {{120f, 60f}, {60f, 120f}}) {
                Phone b = new Phone(hz[0], 3, true, 200_000);
                b.app = steady(1.0, 1.0, untilMs);
                b.main(Math.round(100e6), b.pacer::wantFrame);
                b.runUntil(Math.round(500e6));
                int bBefore = b.rates.size();
                double[] got = displayChangedAt(b, Math.round(500e6) + 1, () -> b.pacer.topRate = hz[1]);
                boolean ok = got[0] == 1 && got[1] == hz[1] && b.rates.get(bBefore)[1] == hz[1] && b.rate == hz[1];
                topFollowed &= ok;
                topSaid += (untilMs > 1000 ? "motion " : "countdown ") + hz[0] + "->" + hz[1] + ": said=" + got[0]
                        + " " + ratesFrom(b, bBefore) + "; ";
            }
        }
        check("displayChanged with a new highest rate (120->60, 60->120) says the new display's highest", topFollowed, topSaid);

        // (3) setRate fails on the revote: rateSaid stays the last really said, and the next frame says it again, even
        // when the new display's highest equals the old (not cut short by the rate said being the same).
        boolean failOk = true;
        String failSaid = "";
        for (float newTop : new float[] {60f, 120f}) {
            Phone c = new Phone(120, 3, true, 200_000);
            c.app = steady(1.0, 1.0, 2000);
            c.main(Math.round(100e6), c.pacer::wantFrame);
            c.runUntil(Math.round(300e6));
            int cBefore = c.rates.size();
            double[] got = displayChangedAt(c, Math.round(300e6) + 1, () -> {
                c.pacer.topRate = newTop;
                c.failNextSetRate = 1;
            });
            boolean ok = got[0] == 0 && got[1] == 120f && c.failNextSetRate == 0
                    && c.rates.size() == cBefore + 1 && c.rates.get(cBefore)[1] == newTop && c.pacer.rateSaid() == newTop;
            failOk &= ok;
            failSaid += "120->" + newTop + ": saidAtChange=" + got[0] + ", rateSaidAtChange=" + got[1] + ", then "
                    + ratesFrom(c, cBefore) + "; ";
        }
        // and in the countdown (no frame coming): the release still goes to the surface after a failed revote
        Phone c3 = new Phone(120, 3, true, 200_000);
        c3.app = steady(1.0, 1.0, 250);
        c3.main(Math.round(100e6), c3.pacer::wantFrame);
        c3.runUntil(Math.round(600e6));
        int c3Before = c3.rates.size();
        double[] got3 = displayChangedAt(c3, Math.round(600e6) + 1, () -> c3.failNextSetRate = 1);
        c3.runUntil(Math.round(1500e6));
        boolean releasedAfterFail = got3[0] == 0 && got3[1] == 120f && c3.rates.size() == c3Before + 1
                && c3.rates.get(c3Before)[1] == 0f && c3.pacer.rateSaid() == 0f;
        failOk &= releasedAfterFail;
        failSaid += "countdown: saidAtChange=" + got3[0] + ", then " + ratesFrom(c3, c3Before);
        check("displayChanged whose setRate fails keeps rateSaid the last said and the next rate said reaches the surface",
                failOk, failSaid);

        // (4) Nothing said (still, the countdown done): displayChanged calls no setRate.
        Phone d = new Phone(120, 3, true, 200_000);
        d.app = steady(1.0, 1.0, 250);
        d.main(Math.round(100e6), d.pacer::wantFrame);
        d.runUntil(Math.round(1600e6));
        int dBefore = d.rates.size();
        float dSaid = d.pacer.rateSaid();
        d.at(Math.round(1600e6) + 1, () -> {
            d.pacer.topRate = 60f;
            d.postDrawing(d.pacer::displayChanged);
        });
        d.runUntil(Math.round(2000e6));
        check("displayChanged with nothing said calls no setRate", dSaid == 0f && d.rates.size() == dBefore && d.rate == 0f,
                "saidBefore=" + dSaid + ", new=" + ratesFrom(d, dBefore));

        // (5) Paced 20 Hz said: said again as 20 Hz, still paced, then released as before when the clock's motion ends.
        boolean pacedOk = true;
        String pacedSaid = "";
        for (boolean ltpo : new boolean[] {false, true}) {
            Phone e = new Phone(120, 3, true, 200_000);
            e.ltpo = ltpo;
            e.app = new App() {
                @Override public double work(int f, double now) { return 1.0; }
                @Override public double gpu(int f, double now) { return 1.0; }
                @Override public boolean more(int f, double now) { return false; }
                @Override public float paced(int f, double now) { return now < 800 ? 20f : 0f; }
            };
            e.main(Math.round(100e6), e.pacer::wantPacedFrame);
            e.runUntil(Math.round(400e6));
            int eBefore = e.rates.size();
            boolean wasPaced = e.pacer.isPacedActive();
            double[] got = displayChangedAt(e, Math.round(400e6) + 1, null);
            boolean resaid = got[0] == 1 && got[1] == 20f && got[2] == 1 && e.rates.get(eBefore)[1] == 20f;
            e.runUntil(Math.round(1200e6));
            boolean ever120 = false;
            for (double[] r : e.rates) if (r[1] == 120f) ever120 = true;
            boolean ok = wasPaced && resaid && e.rate == 0f && !e.pacer.isPacedActive() && !ever120;
            pacedOk &= ok;
            pacedSaid += (ltpo ? "LTPO" : "fixed") + ": wasPaced=" + wasPaced + ", resaid=" + resaid + " "
                    + ratesFrom(e, eBefore) + ", ever120=" + ever120 + "; ";
        }
        check("displayChanged while paced says the paced rate again, stays paced and releases as before", pacedOk, pacedSaid);

        // (6) A motion's countdown under way is kept (surfaceReset would end it): released about a second after the motion.
        Phone f = new Phone(120, 3, true, 200_000);
        f.app = steady(1.0, 1.0, 250);
        f.main(Math.round(100e6), f.pacer::wantFrame);
        f.runUntil(Math.round(600e6));
        int fBefore = f.rates.size();
        f.at(Math.round(600e6) + 1, () -> f.postDrawing(f.pacer::displayChanged));
        f.runUntil(Math.round(1100e6));
        boolean heldInCountdown = f.rate == 120f && f.rates.size() == fBefore + 1;
        f.runUntil(Math.round(1500e6));
        check("displayChanged keeps the motion's countdown: 120 Hz said again then released about a second after the motion",
                heldInCountdown && f.rate == 0f && f.pacer.rateSaid() == 0f,
                "held=" + heldInCountdown + ", at1500=" + f.rate + " " + ratesFrom(f, fBefore));

        // (7) A finger down kept across displayChanged (the gesture state is not cleared).
        Phone g = new Phone(120, 3, true, 200_000);
        g.app = steady(1.0, 1.0, 250);
        g.main(Math.round(100e6), () -> {
            g.pacer.touching = true;
            g.pacer.wantFrame();
        });
        g.runUntil(Math.round(600e6));
        g.at(Math.round(600e6) + 1, () -> g.postDrawing(g.pacer::displayChanged));
        g.runUntil(Math.round(2000e6));
        check("displayChanged keeps a finger's hold on the display's highest rate", g.rate == 120f && g.pacer.touching,
                "rate=" + g.rate);

        // (8) What counts as another display: id, physical mode size or rotation; not the refresh rate (LTPO) alone.
        FramePacer.DisplayShape open = new FramePacer.DisplayShape(0, 2208, 1840, 0);
        boolean shapes = !open.movedFrom(null)
                && !new FramePacer.DisplayShape(0, 2208, 1840, 0).movedFrom(open)
                && new FramePacer.DisplayShape(1, 2208, 1840, 0).movedFrom(open)
                && new FramePacer.DisplayShape(0, 1080, 2376, 0).movedFrom(open)
                && new FramePacer.DisplayShape(0, 2208, 1841, 0).movedFrom(open)
                && new FramePacer.DisplayShape(0, 2208, 1840, 1).movedFrom(open);
        check("DisplayShape: first read, and the refresh rate alone, are no display change; id, mode size, rotation are",
                shapes, "");
    }

    /** 7. setRate failure does not clear isPacedActive early, and stillFor retries a failed setRate(0) on next vsync. */
    static void setRateFailureRetryCase() {
        Phone ph = new Phone(120, 3, true, 200_000);
        ph.app = new App() {
            @Override public double work(int f, double now) { return 1.0; }
            @Override public double gpu(int f, double now) { return 1.0; }
            @Override public boolean more(int f, double now) { return false; }
            @Override public float paced(int f, double now) { return now < 250 ? 20f : 0f; }
        };
        ph.main(Math.round(100e6), ph.pacer::wantPacedFrame);
        ph.runUntil(Math.round(220e6));
        // Fail the first setRate(120) during recheckRate: pacedActive must stay true so next call retries
        ph.at(Math.round(230e6), () -> {
            ph.failNextSetRate = 1;
            ph.glSettling = true;
            ph.postDrawing(ph.pacer::recheckRate);
        });
        ph.runUntil(Math.round(235e6));
        boolean stayedPacedAfterFail = ph.pacer.isPacedActive() && ph.rate == 20f;
        // Retry succeeds
        ph.at(Math.round(240e6), () -> ph.postDrawing(ph.pacer::recheckRate));
        ph.runUntil(Math.round(245e6));
        boolean liftedOnRetry = !ph.pacer.isPacedActive() && ph.rate == 120f;
        // End glSettling at 260ms, and fail the final setRate(0) once right before expiry (~1260ms)
        ph.at(Math.round(260e6), () -> ph.glSettling = false);
        ph.at(Math.round(1200e6), () -> ph.failNextSetRate = 1);
        ph.runUntil(Math.round(1500e6));
        boolean retriedZeroSuccess = ph.rate == 0f;
        check("setRate failure preserves isPacedActive for retry, and stillFor retries failed setRate(0)",
                stayedPacedAfterFail && liftedOnRetry && retriedZeroSuccess,
                "stayedPaced=" + stayedPacedAfterFail + ", liftedOnRetry=" + liftedOnRetry
                        + ", retriedZero=" + retriedZeroSuccess);
    }

    /** 8. WakeReq atomic merge upgrades in place in both orders (delivering on time at T with externalDemand) and rejects stale tokens. */
    static void wakeReqAtomicMergeCase() {
        Phone ph = new Phone(120, 3, true, 200_000);
        ph.app = steady(1.0, 1.0, -1);
        final boolean[] seenExternal = {false};
        ph.onFrameEnded = (ext, r) -> seenExternal[0] = ext;
        // Order A: paced(T) already scheduled -> external(T) upgrades p1 IN PLACE (returns null) -> p1 fires on time at T as external!
        long tA = 24 * ph.period;
        FramePacer.WakeReq p1 = ph.pacer.scheduleWake(tA / 1e6, true);
        FramePacer.WakeReq e1 = ph.pacer.scheduleWake(tA / 1e6, false);
        boolean upgradedInPlace = p1 != null && e1 == null && !p1.isPacedOnly() && ph.pacer.isWakeCurrent(p1);
        ph.main(tA - ph.period, () -> ph.wakeAt(p1));
        ph.runUntil(tA + 2 * ph.period);
        boolean orderADelivered = upgradedInPlace && seenExternal[0] && ph.drawn.size() == 1;

        // Order B: external(T) -> paced(T) keeps external (returns null), delivers at T with externalDemand=true
        seenExternal[0] = false;
        long tB = 48 * ph.period;
        FramePacer.WakeReq e2 = ph.pacer.scheduleWake(tB / 1e6, false);
        FramePacer.WakeReq p2 = ph.pacer.scheduleWake(tB / 1e6, true);
        boolean keptExternal = e2 != null && p2 == null && !e2.isPacedOnly() && ph.pacer.isWakeCurrent(e2);
        ph.main(tB - ph.period, () -> ph.wakeAt(e2));
        ph.runUntil(tB + 2 * ph.period);
        boolean orderBDelivered = keptExternal && seenExternal[0] && ph.drawn.size() == 2;

        // Earlier deadline and clearWake() reject stale tokens
        FramePacer.WakeReq later = ph.pacer.scheduleWake(500.0, false);
        FramePacer.WakeReq earlier = ph.pacer.scheduleWake(450.0, true);
        boolean superseded = earlier != null && ph.pacer.isWakeCurrent(earlier)
                && ph.pacer.fireWake(later, 500_000_000L, 0) == 0;
        ph.pacer.clearWake();
        boolean cleared = !ph.pacer.isWakeCurrent(earlier) && ph.pacer.fireWake(earlier, 450_000_000L, 0) == 0;
        check("WakeReq atomic merge upgrades in place in both orders and rejects superseded/cleared tokens",
                orderADelivered && orderBDelivered && superseded && cleared,
                "orderA=" + orderADelivered + ", orderB=" + orderBDelivered
                        + ", superseded=" + superseded + ", cleared=" + cleared);
    }

    /** 9. wakeFrameNow + same-vsync vsyncCame in BOTH orders renders once, preserves shows, and keeps external demand. */
    static void wakeFrameNowSameVsyncNoDuplicateCase() {
        // Order 1: fireWake(req, v, shows) first, then queued vsyncCame(v, shows)
        Phone ph1 = new Phone(120, 3, true, 200_000);
        ph1.app = steady(1.0, 1.0, -1);
        long v = 12 * ph1.period;
        long expectedShows = v + 2 * ph1.period;
        final boolean[] ext1 = {false};
        ph1.onFrameEnded = (ext, r) -> ext1[0] = ext;
        ph1.main(v - ph1.period / 2, () -> {
            FramePacer.WakeReq req = ph1.pacer.scheduleWake(v / 1e6, false);
            ph1.nextVsync.add(() -> {
                ph1.pacer.fireWake(req, v, expectedShows);
                ph1.pacer.vsyncCame(v, expectedShows);
            });
        });
        ph1.runUntil(v + 3 * ph1.period);
        boolean ok1 = ph1.drawn.size() == 1 && ext1[0] && ph1.pacer.vsyncAt()[1] == expectedShows;

        // Order 2: vsyncCame(v, shows) first -> logic thread already consumed appWanted before clearWake() -> fireWake(req, v, shows)
        Phone ph2 = new Phone(120, 3, true, 200_000);
        ph2.app = new App() {
            @Override public double work(int f, double now) { return 1.0; }
            @Override public double gpu(int f, double now) { return 1.0; }
            @Override public boolean more(int f, double now) { return false; }
            @Override public float paced(int f, double now) { return 20f; }
        };
        final long[] shows2 = {0};
        final float[] rateAtV = {0f};
        final int[] count2 = {0};
        ph2.onFrameEnded = (ext, r) -> { if (count2[0]++ == 0) rateAtV[0] = r; };
        ph2.main(v - ph2.period / 2, () -> {
            ph2.pacer.wantPacedFrame();
            FramePacer.WakeReq req = ph2.pacer.scheduleWake(v / 1e6, false);
            ph2.nextVsync.add(() -> {
                // wantPacedFrame()'s postVsync callback already ran vsyncCame(v, expectedShows) earlier in this vsync
                ph2.pacer.fireWake(req, v, expectedShows);
                shows2[0] = ph2.pacer.vsyncAt()[1];
            });
        });
        ph2.runUntil(v + ph2.period / 2);
        boolean ok2 = ph2.renderRequests == 1 && ph2.drawn.size() == 1 && shows2[0] == expectedShows && rateAtV[0] == 20f;
        ph2.main(v + 3 * ph2.period / 4, ph2.pacer::wantFrame);
        ph2.runUntil(v + 2 * ph2.period);
        ok2 &= ph2.drawn.size() == 2 && ph2.rate == 120f;


        check("wakeFrameNow + same-vsync vsyncCame in both orders renders once, preserves shows, keeps external",
                ok1 && ok2,
                "ok1=" + ok1 + " (drawn=" + ph1.drawn.size() + "), ok2=" + ok2 + " (drawn=" + ph2.drawn.size() + ", rate=" + rateAtV[0] + ")");
    }

    /** A same-vsync wake arriving during the build belongs to that frame. */
    static void sameVsyncExternalAfterBeginBeforeEndedCase() {
        for (boolean nextExternal : new boolean[] {false, true}) {
            Phone ph = new Phone(120, 3, true, 200_000);
            long t = 12 * ph.period;
            ph.pacer.wantPacedFrame();
            ph.pacer.vsyncCame(t, t + 2 * ph.period);
            FramePacer.Taken taken = ph.pacer.takeRender();
            FramePacer.Begun frame = ph.pacer.begin(taken.vsyncAt, t + ph.wake, taken.external);
            FramePacer.WakeReq req = ph.pacer.scheduleWake(t / 1e6, false);
            ph.pacer.fireWake(req, t, t + 2 * ph.period);
            ph.pacer.ended(false, false, frame.following, 20f, frame.externalDemand);
            float first = ph.rate;
            FramePacer.Begun next = pacedBeat(ph, t + ph.period, nextExternal, 20f, false);
            float second = ph.rate;
            // An external third frame can pair only with an external second frame.
            pacedBeat(ph, t + 2 * ph.period, true, 20f, false);
            float expected = nextExternal ? 120f : 20f;
            check("same-vsync wake during build counts on T (external T+1=" + nextExternal + ")",
                    !frame.externalDemand && first == 20f && next.externalDemand == nextExternal
                            && second == expected && ph.rate == expected,
                    "rates=" + first + "/" + second + "/" + ph.rate);
        }
    }

    /** 11. Astra #2: concurrent scheduleWake(T, false) vs fireWake(p1, T, shows) never leaves a duplicate token after external delivery. */
    static void wakeReqConcurrentUpgradeNoDuplicateCase() {
        boolean ok = true;
        int rounds = 200;
        for (int r = 0; r < rounds && ok; r++) {
            Phone ph = new Phone(120, 3, true, 200_000);
            long t = 24 * ph.period;
            double atMs = t / 1e6;
            FramePacer.WakeReq p1 = ph.pacer.scheduleWake(atMs, true);
            java.util.concurrent.CountDownLatch go = new java.util.concurrent.CountDownLatch(1);
            final FramePacer.WakeReq[] second = {null};
            Thread upgrader = new Thread(() -> {
                try { go.await(); } catch (InterruptedException ignored) {}
                second[0] = ph.pacer.scheduleWake(atMs, false);
            });
            upgrader.start();
            go.countDown();
            int res = ph.pacer.fireWake(p1, t, t + 2 * ph.period);
            try { upgrader.join(); } catch (InterruptedException ignored) {}
            if (res != 2) ok = false;
            // If fireWake consumed p1 as external (!p1.isPacedOnly()), upgrader must have upgraded p1 in place (second[0] == null).
            if (res == 2 && !p1.isPacedOnly() && second[0] != null) ok = false;
            // Conversely, if p1 was consumed as pacedOnly, upgrader saw wakeReq==null and installed a valid external token.
            if (res == 2 && p1.isPacedOnly()
                    && (second[0] == null || second[0].isPacedOnly() || !ph.pacer.isWakeCurrent(second[0]))) ok = false;
        }
        check("concurrent scheduleWake(T,false) vs fireWake(p1,T) never duplicates an already-upgraded token",
                ok, "rounds=" + rounds);
    }

    /** 12. Astra #1 (ahead): ask(true) claiming ahead + same-vsync fireWake renders once without duplicating. */
    static void aheadClaimedThenSameVsyncFireWakeCase() {
        Phone ph = new Phone(120, 3, true, 200_000);
        ph.app = steady(1.0, 1.0, -1);
        long t = 12 * ph.period;
        long shows = t + 2 * ph.period;
        ph.main(t - ph.period / 2, () -> {
            FramePacer.WakeReq req = ph.pacer.scheduleWake(t / 1e6, false);
            ph.nextVsync.add(() -> {
                // 1) vsyncCame with no pending demand stores ahead=true for vsync t
                ph.pacer.vsyncCame(t, shows);
                // 2) wantFrame() claims ahead via ask(true) and sets lastAppDispatchedVsyncNs=t (renderRequests == 1)
                ph.pacer.wantFrame();
                // 3) Main thread delivers fireWake(req, t, shows) for the same vsync t -> must NOT request a second render
                ph.pacer.fireWake(req, t, shows);
            });
        });
        ph.runUntil(t + 3 * ph.period);
        check("ask(true) claiming ahead deduplicates same-vsync fireWake (renders once)",
                ph.renderRequests == 1 && ph.drawn.size() == 1,
                "renderRequests=" + ph.renderRequests + ", drawn=" + ph.drawn.size());
    }

    /** 13. Astra #1: picture-only dispatch at T does NOT steal T+1's appWanted; T+1 dispatches cleanly and deduplicates same-vsync fireWake. */
    static void pictureUpgradedThenSameVsyncFireWakeCase() {
        Phone ph = new Phone(120, 3, true, 200_000);
        long t1 = 12 * ph.period;
        long t2 = 13 * ph.period;
        long shows1 = t1 + 2 * ph.period;
        long shows2 = t2 + 2 * ph.period;
        final long[] begunVsync = {0, 0};
        final boolean[] picStayedPicture = {false};
        final int[] drawnCount = {0};
        ph.main(t1 - ph.period / 2, () -> {
            ph.pacer.picturesOnly.set(true);
            ph.nextVsync.add(() -> {
                // 1) vsyncCame(T1, shows1) dispatches picture-only (appDispatched == false, renderRequests == 1)
                ph.pacer.vsyncCame(t1, shows1);
                // 2) wantFrame() queues appWanted=true for T2 (ahead is false, so appDispatched stays false)
                ph.pacer.wantFrame();
                // 3) Picture callback runs takeRender(): must stay picture-only (NOT steal T2's appWanted!)
                FramePacer.Taken tkPic = ph.pacer.takeRender();
                ph.renderRequested = false;
                picStayedPicture[0] = !tkPic.app && tkPic.pictured;
                ph.pacer.redrawn();
                // 4) T2 arrives: vsyncCame(T2, shows2) dispatches T2 (appDispatched == true, renderRequests == 2)
                FramePacer.WakeReq req2 = ph.pacer.scheduleWake(t2 / 1e6, false);
                ph.pacer.vsyncCame(t2, shows2);
                FramePacer.Taken tk2 = ph.pacer.takeRender();
                ph.renderRequested = false;
                // 5) Before clearWake(), main thread delivers fireWake(req2, T2, shows2) -> must deduplicate (renderRequests stays 2)
                ph.pacer.fireWake(req2, t2, shows2);
                if (tk2.app) {
                    FramePacer.Begun b = ph.pacer.begin(tk2.vsyncAt, t2 + 200_000L, tk2.external);
                    ph.pacer.clearWake();
                    begunVsync[0] = b.vsync;
                    begunVsync[1] = b.shows;
                    ph.pacer.ended(false, false, b.following, 0f, b.externalDemand);
                    drawnCount[0]++;
                }
            });
        });
        ph.runUntil(t1 + 3 * ph.period);
        boolean ok = picStayedPicture[0] && ph.renderRequests == 2 && drawnCount[0] == 1 && ph.drawn.size() == 0
                && begunVsync[0] == t2 && begunVsync[1] == shows2;
        check("picture-only dispatch at T does not steal T+1 appWanted, and T+1 deduplicates same-vsync fireWake",
                ok, "picStayed=" + picStayedPicture[0] + ", renderRequests=" + ph.renderRequests
                        + ", drawn=" + drawnCount[0] + "+" + ph.drawn.size()
                        + ", begun=" + begunVsync[0] + "/" + begunVsync[1]);
    }

    /** 14. Astra #2: flushDeferredVsync atomically publishes (vsyncAt, appWanted) against concurrent picture takeRender(). */
    static void imeFlushAtomicWithPendingPictureCase() {
        boolean ok = true;
        int rounds = 200;
        for (int r = 0; r < rounds && ok; r++) {
            Phone ph = new Phone(120, 3, true, 200_000);
            long tPrev = 10 * ph.period;
            long tCur = 12 * ph.period;
            long expectedShows = tCur + 2 * ph.period;
            // Seed vsyncAt with previous vsync T-1 and a pending pictureOnly redraw
            ph.pacer.vsyncCame(tPrev, tPrev + 2 * ph.period);
            ph.pacer.takeRender();
            ph.pacer.picturesOnly.set(true);
            ph.pacer.setImeMoving(true);
            FramePacer.WakeReq req = ph.pacer.scheduleWake(tCur / 1e6, false);
            ph.pacer.fireWake(req, tCur, expectedShows);
            // Race flushDeferredVsync (via setImeMoving(false)) on main vs pending picture takeRender() on drawing thread
            java.util.concurrent.CountDownLatch go = new java.util.concurrent.CountDownLatch(1);
            final FramePacer.Taken[] picTaken = {null};
            Thread drawer = new Thread(() -> {
                try { go.await(); } catch (InterruptedException ignored) {}
                picTaken[0] = ph.pacer.takeRender();
            });
            drawer.start();
            go.countDown();
            ph.pacer.setImeMoving(false);
            try { drawer.join(); } catch (InterruptedException ignored) {}
            // Check invariant: if drawer saw app==true, it MUST see (tCur, expectedShows), never tPrev!
            int appFrames = 0;
            long seenT = 0, seenShows = 0;
            if (picTaken[0].app) {
                appFrames++;
                seenT = picTaken[0].vsyncAt[0];
                seenShows = picTaken[0].vsyncAt[1];
            }
            // Drain any remaining app frame scheduled by flushDeferredVsync
            FramePacer.Taken second = ph.pacer.takeRender();
            if (second.app) {
                appFrames++;
                seenT = second.vsyncAt[0];
                seenShows = second.vsyncAt[1];
            }
            if (appFrames != 1 || seenT != tCur || seenShows != expectedShows) ok = false;
        }
        check("flushDeferredVsync publishes (vsyncAt, appWanted) atomically against concurrent picture takeRender()",
                ok, "rounds=" + rounds);
    }

    /** 13. Astra #2/#3: during imeMoving, fireWake coalesces into deferredVsync (with frameNow, flush, or pending pictureFrame). */
    static void imeMovingFireWakeCoalescesCase() {
        // (a) vsyncCame(T, shows) -> fireWake(req, T, shows) -> inset update + frameNow(): 1 frame, sees new inset, keeps shows.
        Phone ph1 = new Phone(120, 3, true, 200_000);
        final int[] inset = {0};
        final int[] seenInset = {-1};
        final long[] seenShows = {0};
        ph1.app = new App() {
            @Override public double work(int f, double now) {
                seenInset[0] = inset[0];
                seenShows[0] = ph1.pacer.vsyncAt()[1];
                return 1.0;
            }
            @Override public double gpu(int f, double now) { return 1.0; }
            @Override public boolean more(int f, double now) { return false; }
        };
        long t = 12 * ph1.period;
        long expectedShows = t + 2 * ph1.period;
        ph1.main(t - ph1.period / 2, () -> {
            ph1.pacer.setImeMoving(true);
            FramePacer.WakeReq req = ph1.pacer.scheduleWake(t / 1e6, true);
            ph1.nextVsync.add(() -> {
                ph1.pacer.fireWake(req, t, expectedShows);
            });
            ph1.onInsets = () -> {
                inset[0] = 320;
                ph1.pacer.frameNow();
                ph1.onInsets = null;
            };
        });
        ph1.runUntil(t + 2 * ph1.period);
        boolean okWithProgress = ph1.drawn.size() == 1 && seenInset[0] == 320 && seenShows[0] == expectedShows;

        // (b) No onProgress/frameNow(): flushDeferredVsync delivers 1 frame with expectedShows preserved.
        Phone ph2 = new Phone(120, 3, true, 200_000);
        ph2.app = steady(1.0, 1.0, -1);
        ph2.main(t - ph2.period / 2, () -> {
            ph2.pacer.setImeMoving(true);
            FramePacer.WakeReq req = ph2.pacer.scheduleWake(t / 1e6, false);
            ph2.nextVsync.add(() -> ph2.pacer.fireWake(req, t, expectedShows));
        });
        ph2.runUntil(t + 2 * ph2.period);
        boolean okFlushOnly = ph2.drawn.size() == 1 && ph2.pacer.vsyncAt()[1] == expectedShows;

        // (c) Pending pictureFrame redraw running between fireWake and onProgress must NOT consume deferredWakeApp prematurely.
        Phone ph3 = new Phone(120, 3, true, 200_000);
        final int[] inset3 = {0};
        final int[] seenInset3 = {-1};
        final long[] seenShows3 = {0};
        final int[] drawnAfterPicture = {-1};
        ph3.app = new App() {
            @Override public double work(int f, double now) {
                seenInset3[0] = inset3[0];
                seenShows3[0] = ph3.pacer.vsyncAt()[1];
                return 1.0;
            }
            @Override public double gpu(int f, double now) { return 1.0; }
            @Override public boolean more(int f, double now) { return false; }
        };
        ph3.main(t - ph3.period / 2, () -> {
            ph3.pacer.picturesOnly.set(true);
            ph3.pacer.setImeMoving(true);
            FramePacer.WakeReq req = ph3.pacer.scheduleWake(t / 1e6, true);
            ph3.nextVsync.add(() -> {
                ph3.pacer.fireWake(req, t, expectedShows);
                // Pending picture-only redraw runs before onProgress/frameNow(): must stay picture-only (drawn == 0)
                ph3.drawFrame();
                drawnAfterPicture[0] = ph3.drawn.size();
            });
            ph3.onInsets = () -> {
                inset3[0] = 320;
                ph3.pacer.frameNow();
                ph3.onInsets = null;
            };
        });
        ph3.runUntil(t + 2 * ph3.period);
        boolean okPictureBeforeProgress = drawnAfterPicture[0] == 0 && ph3.drawn.size() == 1
                && seenInset3[0] == 320 && seenShows3[0] == expectedShows;

        check("imeMoving coalesces fireWake into deferredVsync (onProgress, flush, and pending pictureFrame) preserving shows",
                okWithProgress && okFlushOnly && okPictureBeforeProgress,
                "withProgress=" + okWithProgress + " (drawn=" + ph1.drawn.size() + ", inset=" + seenInset[0]
                        + "), flushOnly=" + okFlushOnly + " (drawn=" + ph2.drawn.size()
                        + "), picBefore=" + okPictureBeforeProgress + " (afterPic=" + drawnAfterPicture[0]
                        + ", drawn=" + ph3.drawn.size() + ", inset=" + seenInset3[0] + ")");
    }

    /** A request arriving after takeRender boosts the pending work and belongs to the next frame. */
    static void wantFrameBetweenTakeAndBeginPreservesExternalCase() {
        Phone ph = new Phone(120, 3, true, 200_000);
        long t1 = 12 * ph.period;
        long t2 = 13 * ph.period;
        // Frame T is a pure paced frame
        ph.pacer.wantPacedFrame();
        ph.pacer.vsyncCame(t1, t1 + 2 * ph.period);
        FramePacer.Taken tk1 = ph.pacer.takeRender();
        // External wantFrame() arrives AFTER T's takeRender() and BEFORE T's begin()!
        ph.pacer.wantFrame();
        FramePacer.Begun b1 = ph.pacer.begin(tk1.vsyncAt, t1 + 200_000L, tk1.external);
        ph.pacer.ended(false, false, b1.following, 20f, b1.externalDemand);
        float rateT = ph.rate;

        // Frame T+1 runs on the next vsync (even with paced=20f): it must receive the isolated external demand.
        ph.pacer.vsyncCame(t2, t2 + 2 * ph.period);
        FramePacer.Taken tk2 = ph.pacer.takeRender();
        FramePacer.Begun b2 = ph.pacer.begin(tk2.vsyncAt, t2 + 200_000L, tk2.external);
        ph.pacer.ended(false, false, b2.following, 20f, b2.externalDemand);
        float rateT1 = ph.rate;

        // (T+1's paced step keeps the highest T said for its second rather than bouncing back to 20 Hz)
        boolean ok = !tk1.external && !b1.externalDemand && rateT == 120f
                && tk2.external && b2.externalDemand && rateT1 == 120f && !ph.pacer.isPacedActive();
        check("wantFrame() between takeRender() and begin() is not stolen by T (T+1 keeps external and T's 120 Hz)",
                ok, "tk1.ext=" + tk1.external + ", rateT=" + rateT + ", tk2.ext=" + tk2.external + ", rateT1=" + rateT1);
    }

    /** 16. Astra #2: ONE-mode extra GL callback before T+1 does not steal T+1's appWanted or clear askedAtEnd, always redrawing validly. */
    static void oneModeFlushStalePictureDoesNotDoubleDrawCase() {
        Phone ph = new Phone(120, 3, true, 200_000);
        final boolean[] systemFrameNeeded = {false};
        final boolean[] nextMore = {true};
        final int[] appDraws = {0}, redraws = {0}, swaps = {0}, picActivity = {0};
        final java.util.List<Long> begunVsyncs = new java.util.ArrayList<>();
        final double[] lastLate = {0.0};
        Runnable oneOnDrawFrame = () -> {
            FramePacer.Taken tk = ph.pacer.takeRender();
            boolean sys = systemFrameNeeded[0];
            systemFrameNeeded[0] = false;
            if (!tk.app && !sys) {
                redraws[0]++;
                if (tk.pictured) {
                    picActivity[0]++;
                    ph.pacer.redrawn();
                }
                swaps[0]++; // GLSurfaceView unconditionally calls eglSwapBuffers after onDrawFrame
                return;
            }
            FramePacer.Begun b = ph.pacer.begin(tk.vsyncAt, ph.now, tk.external);
            begunVsyncs.add(b.vsync);
            lastLate[0] = b.late;
            boolean more = nextMore[0];
            nextMore[0] = false;
            ph.pacer.ended(more, false, b.following, 0f, b.externalDemand);
            appDraws[0]++;
            swaps[0]++;
        };

        long t1 = 12 * ph.period;
        long t2 = t1 + 2 * ph.period; // deliberately 1 refresh late to prove askedAtEnd survived Callback 2!
        long shows1 = t1 + 2 * ph.period;
        long shows2 = t2 + 2 * ph.period;
        // Pending picture redraw + IME flushDeferredVsync publishes (t1, shows1)
        ph.pacer.pictureFrame();
        ph.pacer.setImeMoving(true);
        FramePacer.WakeReq req = ph.pacer.scheduleWake(t1 / 1e6, false);
        ph.pacer.fireWake(req, t1, shows1);
        ph.pacer.setImeMoving(false); // flushDeferredVsync publishes appWanted=true, appDispatched=true for t1
        // Callback 1 builds T1 and calls ended(more=true) -> sets askedAtEnd=true & wantFrame() for T2 (appDispatched=false!)
        ph.now = t1 + 200_000L;
        oneOnDrawFrame.run();
        // Callback 2 (extra GL callback before T2's vsyncCame): must NOT steal T2's appWanted or clear askedAtEnd!
        oneOnDrawFrame.run();
        int appAfterExtra = appDraws[0], swapsAfterExtra = swaps[0], validAfterExtra = appDraws[0] + redraws[0];
        // Now T2 arrives 1 refresh late -> Callback 3 builds T2 with b.late > 0 (proving askedAtEnd was intact!)
        ph.now = t2;
        ph.pacer.vsyncCame(t2, shows2);
        ph.now = t2 + 200_000L;
        oneOnDrawFrame.run();
        int appAfterT2 = appDraws[0];
        double lateAtT2 = lastLate[0];

        // System onSurfaceChanged (systemFrameNeeded=true) builds an app frame even when !app && !pictured
        systemFrameNeeded[0] = true;
        oneOnDrawFrame.run();
        int appAfterResize = appDraws[0];

        // System expose (!app && !sys && !pictured) redraws kept frame (valid swap, no extra app frame, no picActivity)
        oneOnDrawFrame.run();
        int appAfterExpose = appDraws[0], validAfterExpose = appDraws[0] + redraws[0];

        boolean seqOk = begunVsyncs.size() >= 2 && begunVsyncs.get(0) == t1 && begunVsyncs.get(1) == t2;
        boolean ok = appAfterExtra == 1 && swapsAfterExtra == 2 && validAfterExtra == 2
                && appAfterT2 == 2 && seqOk && lateAtT2 > 0.0
                && appAfterResize == 3 && appAfterExpose == 3 && validAfterExpose == swaps[0] && picActivity[0] == 0;
        check("ONE-mode extra callback before T+1 does not steal appWanted or clear askedAtEnd (always valid swap)",
                ok, "appAfterExtra=" + appAfterExtra + ", appAfterT2=" + appAfterT2 + ", seqOk=" + seqOk
                        + ", lateAtT2=" + lateAtT2 + ", valid=" + validAfterExpose + "/" + swaps[0]
                        + ", picAct=" + picActivity[0]);
    }

    /** 17. Astra: duplicate vsyncCame(T) in either order (before or after ended(more=true)) never stalls T+1 on real Phone clock. */
    static void duplicateVsyncAtSameTDoesNotStallNextFrameCase() {
        // Order A: vsyncCame(T) -> takeRender()+begin() -> duplicate vsyncCame(T) -> ended(more=true) -> Phone clock alone drives T+1!
        Phone phA = new Phone(120, 3, true, 200_000);
        final double[] nowA = new double[4];
        phA.app = new App() {
            @Override public double work(int f, double now) { if (f < 4) nowA[f] = now; return 1.0; }
            @Override public double gpu(int f, double now) { return 1.0; }
            @Override public boolean more(int f, double now) { return f == 0; }
        };
        long t = 12 * phA.period;
        long shows = t + 2 * phA.period;
        phA.main(t - phA.period / 2, phA.pacer::wantFrame);
        // Duplicate vsyncCame(t, shows) arrives after frame 0's takeRender()+begin() (t+0.2ms) and before ended(more=true) (t+1.2ms)
        phA.main(t + 500_000L, () -> phA.pacer.vsyncCame(t, shows));
        phA.runUntil(t + 4 * phA.period);
        boolean okA = phA.drawn.size() >= 2 && nowA[1] > t / 1e6;

        // Order B: vsyncCame(T) -> takeRender()+begin()+ended(more=true) -> stale-gen duplicate vsyncCame(T, shows, 1L)
        //          -> 0 extra postVsync & T+1 on time; untagged 2-arg vsyncCame(T, shows) fails open without stalling T+1.
        Phone phB = new Phone(120, 3, true, 200_000);
        final double[] nowB = new double[4];
        final int[] postsDeltaB = {-1};
        phB.app = new App() {
            @Override public double work(int f, double now) { if (f < 4) nowB[f] = now; return 0.5; }
            @Override public double gpu(int f, double now) { return 1.0; }
            @Override public boolean more(int f, double now) { return f == 0; }
        };
        phB.main(t - phB.period / 2, phB.pacer::wantFrame);
        // Stale-gen duplicate from T's callback (gen=1) arrives after frame 0's ended(more=true) queued T+1 (gen=2)
        phB.main(t + 1_500_000L, () -> {
            int before = phB.vsyncPosts;
            phB.pacer.vsyncCame(t, shows, 1L);
            postsDeltaB[0] = phB.vsyncPosts - before;
        });
        phB.runUntil(t + 4 * phB.period);
        boolean okB = phB.drawn.size() >= 2 && postsDeltaB[0] == 0
                && Math.abs(nowB[1] - (t + phB.period) / 1e6) < 0.01;

        // Order C: frameNow() at T -> ended(more=true) queues T+1 (gen=1) -> stale-gen duplicate vsyncCame(T, shows, 999L)
        //          -> 0 extra postVsync & T+1 on time; untagged 2-arg vsyncCame(T, shows) also fails open with T+1 on time.
        Phone phC = new Phone(120, 3, true, 200_000);
        final double[] nowC = new double[4];
        final int[] postsDeltaC = {-1};
        phC.app = new App() {
            @Override public double work(int f, double now) { if (f < 4) nowC[f] = now; return 0.5; }
            @Override public double gpu(int f, double now) { return 1.0; }
            @Override public boolean more(int f, double now) { return f == 0; }
        };
        phC.main(t + 100_000L, phC.pacer::frameNow);
        phC.main(t + 1_500_000L, () -> {
            int before = phC.vsyncPosts;
            phC.pacer.vsyncCame(t, shows, 999L);
            postsDeltaC[0] = phC.vsyncPosts - before;
        });
        phC.runUntil(t + 4 * phC.period);
        boolean okC = phC.drawn.size() >= 2 && postsDeltaC[0] == 0
                && Math.abs(nowC[1] - (t + phC.period) / 1e6) < 0.01;

        // Order D: untagged legacy 2-arg duplicate vsyncCame(T, shows) after frameNow()+ended(more=true) fails open
        //          (zero timestamp heuristic): releases active slot, re-posts T+1 (deltaPosts == 1), and delivers T+1 on time.
        Phone phD = new Phone(120, 3, true, 200_000);
        final double[] nowD = new double[4];
        final int[] postsDeltaD = {-1};
        phD.app = new App() {
            @Override public double work(int f, double now) { if (f < 4) nowD[f] = now; return 0.5; }
            @Override public double gpu(int f, double now) { return 1.0; }
            @Override public boolean more(int f, double now) { return f == 0; }
        };
        phD.main(t + 100_000L, phD.pacer::frameNow);
        phD.main(t + 1_500_000L, () -> {
            int before = phD.vsyncPosts;
            phD.pacer.vsyncCame(t, shows);
            postsDeltaD[0] = phD.vsyncPosts - before;
        });
        phD.runUntil(t + 4 * phD.period);
        boolean okD = phD.drawn.size() == 2 && postsDeltaD[0] == 1
                && Math.abs(nowD[1] - (t + phD.period) / 1e6) < 0.01;

        // Order E: matching-gen callback hitting lastFrameNowAt fast path (frameNow at t+1ms -> ended(more=true)
        //          posts gen=1 -> Choreographer delivers gen=1 at latched t with delta 1ms < period/2):
        //          must release gen=1, re-post gen=2 (deltaPosts == 1), and deliver T+1 on time without deadlock.
        Phone phE = new Phone(120, 3, true, 200_000);
        final double[] nowE = new double[4];
        final int[] postsDeltaE = {-1};
        phE.app = new App() {
            @Override public double work(int f, double now) { if (f < 4) nowE[f] = now; return 0.3; }
            @Override public double gpu(int f, double now) { return 1.0; }
            @Override public boolean more(int f, double now) { return f == 0; }
        };
        phE.main(t + 1_000_000L, phE.pacer::frameNow);
        phE.main(t + 2_000_000L, () -> {
            int before = phE.vsyncPosts;
            phE.lastVsyncAt = t;
            List<Runnable> cbs = phE.nextVsync;
            phE.nextVsync = new ArrayList<>();
            for (Runnable r : cbs) r.run();
            postsDeltaE[0] = phE.vsyncPosts - before;
        });
        phE.runUntil(t + 4 * phE.period);
        boolean okE = phE.drawn.size() == 2 && postsDeltaE[0] == 1
                && Math.abs(nowE[1] - (t + phE.period) / 1e6) < 0.01;

        check("duplicate vsyncCame(T) before/after ended(more=true) or frameNow never stalls or double-posts T+1",
                okA && okB && okC && okD && okE, "okA=" + okA + " (drawn=" + phA.drawn.size() + ", t1=" + nowA[1]
                        + "), okB=" + okB + " (deltaPosts=" + postsDeltaB[0] + ", t1=" + nowB[1]
                        + "), okC=" + okC + " (deltaPosts=" + postsDeltaC[0] + ", t1=" + nowC[1]
                        + "), okD=" + okD + " (deltaPosts=" + postsDeltaD[0] + ", drawn=" + phD.drawn.size() + ", t1=" + nowD[1]
                        + "), okE=" + okE + " (deltaPosts=" + postsDeltaE[0] + ", drawn=" + phE.drawn.size() + ", t1=" + nowE[1] + ")");
    }

    /** 18. Opus: wantImmediateFrame() while ahead==true clears ahead on takeRender() so ended(more=true) drives T+1 on real clock. */
    static void wantImmediateFrameClearsAheadForNextFrameCase() {
        Phone ph = new Phone(120, 3, true, 200_000);
        final double[] nows = new double[4];
        ph.app = new App() {
            @Override public double work(int f, double now) { if (f < 4) nows[f] = now; return 1.0; }
            @Override public double gpu(int f, double now) { return 1.0; }
            @Override public boolean more(int f, double now) { return f == 0; }
        };
        long t = 12 * ph.period;
        ph.main(t, () -> {
            // Store ahead=true for vsync t (no pending demand)
            ph.pacer.vsyncCame(t, t + 2 * ph.period);
            // Mid-frame imeBottom change calls wantImmediateFrame() + makeFrame()
            ph.pacer.wantImmediateFrame();
            ph.requestRender();
        });
        ph.runUntil(t + 4 * ph.period);
        boolean ok = ph.drawn.size() >= 2 && nows[1] > t / 1e6;
        check("wantImmediateFrame() while ahead==true clears ahead in takeRender() and drives T+1",
                ok, "drawn=" + ph.drawn.size() + ", t0=" + nows[0] + ", t1=" + nows[1]);
    }

    /** 19. Astra: same-vsync fireWake after begin()->askAhead() does not clear wanted for T+1 or cause double postVsync. */
    static void sameVsyncFireWakeAfterAskAheadDoesNotDoublePostCase() {
        Phone ph = new Phone(120, 3, true, 200_000);
        final double[] nows = new double[4];
        final int[] postsBeforeT = {-1};
        final int[] postsAfterTEnded = {-1};
        ph.app = new App() {
            @Override public double work(int f, double now) {
                if (f < 4) nows[f] = now;
                return f == 1 ? 2.0 : 0.5;
            }
            @Override public double gpu(int f, double now) { return 0.5; }
            @Override public boolean more(int f, double now) { return f <= 1; }
        };
        long tPrev = 12 * ph.period;
        long t = 13 * ph.period;
        long showsT = t + 2 * ph.period;
        // Frame 0 at tPrev ends with more=true -> frame 1 at t calls askAhead() inside begin()!
        ph.main(tPrev - ph.period / 2, ph.pacer::wantFrame);
        ph.at(t - 100_000L, () -> postsBeforeT[0] = ph.vsyncPosts);
        // Schedule an external WakeReq for t, and fire it AFTER frame 1's begin()->askAhead() (t+0.2ms) and BEFORE ended() (t+2.2ms)
        ph.main(t + 1_000_000L, () -> {
            FramePacer.WakeReq req = ph.pacer.scheduleWake(t / 1e6, false);
            if (req != null) ph.pacer.fireWake(req, t, showsT);
        });
        ph.at(t + 3_000_000L, () -> postsAfterTEnded[0] = ph.vsyncPosts);
        ph.runUntil(t + 4 * ph.period);
        int postsForT1 = postsAfterTEnded[0] - postsBeforeT[0];
        boolean ok = ph.drawn.size() >= 3 && postsForT1 == 1
                && Math.abs(nows[2] - (t + ph.period) / 1e6) < 0.01;
        check("same-vsync fireWake after askAhead() preserves wanted for T+1 (1 postVsync, T+1 on time)",
                ok, "postsForT1=" + postsForT1 + ", drawn=" + ph.drawn.size() + ", t2=" + nows[2]);
    }

    /** 20. Astra (reverse order): wantFrame() then fireWake(req, T) in T's vsync callback does not clear T+1's wanted (1 postVsync total). */
    static void wantFrameBeforeFireWakeAtSameTDoesNotDoublePostCase() {
        Phone ph = new Phone(120, 3, true, 200_000);
        final double[] nows = new double[4];
        final int[] postsBefore = {-1};
        final int[] postsAt3ms = {-1};
        final int[] fireRes = {-1};
        ph.app = new App() {
            @Override public double work(int f, double now) { if (f < 4) nows[f] = now; return 0.5; }
            @Override public double gpu(int f, double now) { return 0.5; }
            @Override public boolean more(int f, double now) { return f == 0; }
        };
        long t = 12 * ph.period;
        long showsT = t + 2 * ph.period;
        ph.main(t - ph.period / 2, () -> {
            FramePacer.WakeReq req = ph.pacer.scheduleWake(t / 1e6, false);
            ph.nextVsync.add(() -> {
                postsBefore[0] = ph.vsyncPosts;
                ph.pacer.wantFrame();
                fireRes[0] = ph.pacer.fireWake(req, t, showsT);
            });
        });
        ph.at(t + 3_000_000L, () -> postsAt3ms[0] = ph.vsyncPosts);
        ph.runUntil(t + 4 * ph.period);
        int postsDelta = postsAt3ms[0] - postsBefore[0];
        boolean okNonIme = fireRes[0] == 2 && postsDelta == 1 && ph.drawn.size() >= 2
                && Math.abs(nows[1] - (t + ph.period) / 1e6) < 0.01;

        // (a) IME flushDeferredVsync path (wake-created deferredVsync, no vsyncCame): must NOT clear T+1's wanted!
        Phone phFlush = new Phone(120, 3, true, 200_000);
        final double[] nowsFlush = new double[4];
        final int[] beforeFlush = {-1}, at3msFlush = {-1}, resFlush = {-1};
        phFlush.app = new App() {
            @Override public double work(int f, double now) { if (f < 4) nowsFlush[f] = now; return 0.5; }
            @Override public double gpu(int f, double now) { return 0.5; }
            @Override public boolean more(int f, double now) { return f == 0; }
        };
        phFlush.main(t - phFlush.period / 2, () -> {
            FramePacer.WakeReq req = phFlush.pacer.scheduleWake(t / 1e6, false);
            phFlush.nextVsync.add(() -> {
                beforeFlush[0] = phFlush.vsyncPosts;
                phFlush.pacer.wantFrame();
                phFlush.pacer.setImeMoving(true);
                resFlush[0] = phFlush.pacer.fireWake(req, t, showsT);
            });
        });
        phFlush.at(t + 3_000_000L, () -> at3msFlush[0] = phFlush.vsyncPosts);
        phFlush.runUntil(t + 4 * phFlush.period);
        int deltaFlush = at3msFlush[0] - beforeFlush[0];
        boolean okImeFlush = resFlush[0] == 2 && deltaFlush == 1 && phFlush.drawn.size() >= 2
                && Math.abs(nowsFlush[1] - (t + phFlush.period) / 1e6) < 0.01;

        // (b) IME onInsets/frameNow path (wake-created deferredVsync, no vsyncCame): must NOT clear T+1's wanted!
        Phone phInsets = new Phone(120, 3, true, 200_000);
        final double[] nowsInsets = new double[4];
        final int[] beforeInsets = {-1}, at3msInsets = {-1}, resInsets = {-1};
        phInsets.app = new App() {
            @Override public double work(int f, double now) { if (f < 4) nowsInsets[f] = now; return 0.5; }
            @Override public double gpu(int f, double now) { return 0.5; }
            @Override public boolean more(int f, double now) { return f == 0; }
        };
        phInsets.main(t - phInsets.period / 2, () -> {
            FramePacer.WakeReq req = phInsets.pacer.scheduleWake(t / 1e6, false);
            phInsets.nextVsync.add(() -> {
                beforeInsets[0] = phInsets.vsyncPosts;
                phInsets.pacer.wantFrame();
                phInsets.pacer.setImeMoving(true);
                resInsets[0] = phInsets.pacer.fireWake(req, t, showsT);
            });
            phInsets.onInsets = () -> {
                phInsets.pacer.frameNow();
                phInsets.onInsets = null;
            };
        });
        phInsets.at(t + 3_000_000L, () -> at3msInsets[0] = phInsets.vsyncPosts);
        phInsets.runUntil(t + 4 * phInsets.period);
        int deltaInsets = at3msInsets[0] - beforeInsets[0];
        boolean okImeInsets = resInsets[0] == 2 && deltaInsets == 1 && phInsets.drawn.size() >= 2
                && Math.abs(nowsInsets[1] - (t + phInsets.period) / 1e6) < 0.01;

        check("wantFrame() before fireWake(req, T) preserves T+1 wanted (non-IME, IME flush, IME frameNow)",
                okNonIme && okImeFlush && okImeInsets,
                "nonIme=" + postsDelta + ", imeFlush=" + deltaFlush + " (t1=" + nowsFlush[1]
                        + "), imeInsets=" + deltaInsets + " (t1=" + nowsInsets[1] + ")");
    }

    /** 21. applyRate + scheduleNext matches ended() and covers pacedBefore || pacedNow on paced exit and follow-up frame. */
    static void applyRateScheduleNextEquivalenceCase() {
        Phone ph = new Phone(120, 3, true, 200_000);
        long t1 = 12 * ph.period;
        ph.pacer.wantPacedFrame();
        ph.pacer.vsyncCame(t1, t1 + 2 * ph.period);
        FramePacer.Taken tk1 = ph.pacer.takeRender();
        FramePacer.Begun b1 = ph.pacer.begin(tk1.vsyncAt, t1 + 200_000L, tk1.external);
        boolean pacedBefore1 = ph.pacer.isPacedActive();
        boolean pacedNow1 = ph.pacer.applyRate(false, false, b1.following, 20f, b1.externalDemand);
        ph.pacer.scheduleNext(false);
        boolean ok1 = !pacedBefore1 && pacedNow1 && (pacedBefore1 || pacedNow1)
                && ph.pacer.isPacedActive() && ph.rate == 20f;

        // Exit frame (20 Hz -> 120 Hz): pacedBefore=true, pacedNow=false, pacedBefore || pacedNow == true.
        long t2 = 13 * ph.period;
        ph.pacer.wantFrame();
        ph.pacer.vsyncCame(t2, t2 + 2 * ph.period);
        FramePacer.Taken tk2 = ph.pacer.takeRender();
        FramePacer.Begun b2 = ph.pacer.begin(tk2.vsyncAt, t2 + 200_000L, tk2.external);
        boolean pacedBefore2 = ph.pacer.isPacedActive();
        boolean pacedNow2 = ph.pacer.applyRate(true, false, b2.following, 20f, b2.externalDemand);
        int postsBefore = ph.vsyncPosts;
        ph.pacer.scheduleNext(true);
        ph.runUntil(ph.now);
        boolean ok2 = pacedBefore2 && !pacedNow2 && (pacedBefore2 || pacedNow2)
                && !ph.pacer.isPacedActive() && ph.rate == 120f && ph.vsyncPosts > postsBefore;

        // Following normal interactive frame: pacedBefore=false, pacedNow=false, pacedBefore || pacedNow == false.
        long t3 = 14 * ph.period;
        ph.pacer.vsyncCame(t3, t3 + 2 * ph.period);
        FramePacer.Taken tk3 = ph.pacer.takeRender();
        FramePacer.Begun b3 = ph.pacer.begin(tk3.vsyncAt, t3 + 200_000L, tk3.external);
        boolean pacedBefore3 = ph.pacer.isPacedActive();
        boolean pacedNow3 = ph.pacer.applyRate(true, false, b3.following, 0f, b3.externalDemand);
        ph.pacer.scheduleNext(true);
        boolean ok3 = !pacedBefore3 && !pacedNow3 && !(pacedBefore3 || pacedNow3)
                && !ph.pacer.isPacedActive() && ph.rate == 120f;

        check("applyRate + scheduleNext matches ended() and tracks pacedBefore || pacedNow across exit",
                ok1 && ok2 && ok3, "ok1=" + ok1 + ", ok2=" + ok2 + ", ok3=" + ok3);
    }

    /** 22. cpuDeltaNanos, glWorkNanos, and measureGl separate GL work from raw wall time and measurement flags. */
    static void cpuDeltaAndGlWorkNanosCase() {
        // cpuDeltaNanos edge cases: both -1 (must NOT return 0!), single -1, backwards, normal.
        boolean cpuOk = FramePacer.cpuDeltaNanos(-1L, -1L) == -1L
                && FramePacer.cpuDeltaNanos(-1L, 1_000_000L) == -1L
                && FramePacer.cpuDeltaNanos(1_000_000L, -1L) == -1L
                && FramePacer.cpuDeltaNanos(5_000_000L, 4_000_000L) == -1L
                && FramePacer.cpuDeltaNanos(1_000_000L, 3_000_000L) == 2_000_000L;

        long d0 = 100_000_000L;
        // Non-paced with 48 ms GPU backpressure in swap: must report full 50 ms wall time.
        long nonPaced = FramePacer.glWorkNanos(d0, d0 + 2_000_000L, d0 + 50_000_000L, 2_000_000L, false);
        // Paced with 2 ms CPU and 50 ms wall (eglSwapBuffers sleep): reports 2 ms CPU.
        long pacedSwapSleep = FramePacer.glWorkNanos(d0, d0 + 2_000_000L, d0 + 50_000_000L, 2_000_000L, true);
        // Paced with lazy dequeueBuffer sleep inside draw (48 ms drawWall, 2 ms CPU): reports 2 ms CPU.
        long pacedLazyDequeue = FramePacer.glWorkNanos(d0, d0 + 48_000_000L, d0 + 50_000_000L, 2_000_000L, true);
        // Paced with CPU time unavailable (-1): falls back to pre-swap drawWall (2 ms), not 50 ms swapWall.
        long pacedNoCpu = FramePacer.glWorkNanos(d0, d0 + 2_000_000L, d0 + 50_000_000L, -1L, true);
        // Fallback path (swapEnd used as swapDoneNs, swapCpuEnd used for cpuDelta): excludes lazy dequeue sleep.
        long fallbackPaced = FramePacer.glWorkNanos(
                d0, d0 + 48_000_000L, d0 + 48_000_000L, FramePacer.cpuDeltaNanos(10_000_000L, 12_000_000L), true);

        // measureGl produces both workNs and rawWallNs from the same sample with paced/swapMeasured flags.
        FramePacer.GlTiming mPaced = FramePacer.measureGl(0L, 2_000_000L, 50_000_000L, 2_000_000L, true, true);
        FramePacer.GlTiming mFallback = FramePacer.measureGl(0L, 5_000_000L, 50_000_000L, 2_000_000L, true, false);
        FramePacer.GlTiming mNonPaced = FramePacer.measureGl(0L, 2_000_000L, 50_000_000L, 2_000_000L, false, true);
        boolean dualOk = mPaced.workNs == 2_000_000L && mPaced.rawWallNs == 50_000_000L && mPaced.paced && mPaced.swapMeasured
                && mFallback.workNs == 2_000_000L && mFallback.rawWallNs == 5_000_000L && mFallback.paced && !mFallback.swapMeasured
                && mNonPaced.workNs == 50_000_000L && mNonPaced.rawWallNs == 50_000_000L && !mNonPaced.paced && mNonPaced.swapMeasured;

        boolean workOk = nonPaced == 50_000_000L
                && pacedSwapSleep == 2_000_000L
                && pacedLazyDequeue == 2_000_000L
                && pacedNoCpu == 2_000_000L
                && fallbackPaced == 2_000_000L;
        check("cpuDeltaNanos, glWorkNanos & measureGl preserve backpressure, strip paced sleep, and keep raw wall",
                cpuOk && workOk && dualOk, "cpuOk=" + cpuOk + ", workOk=" + workOk + ", dualOk=" + dualOk);
    }

    /** 23. Production FramePacer.AdpfState end-to-end: IME wake, 60 Hz cap, failed vote, gesture release, stale matrix. */
    static void adpfTargetNanosAndTouchBoostCase() {
        long period50ms = 50_000_000L;
        long period33ms = 33_333_333L;
        long period16ms = 16_666_667L;
        long period8ms = 8_333_333L;
        long expectedTopTarget = (long) (1e9 / 120f) * 7L / 10L;  // 5_833_333 ns
        long expected60Target = period16ms * 7L / 10L;            // 11_666_666 ns
        long expectedPacedTarget = period50ms * 7L / 10L;         // 35_000_000 ns

        final List<Long> targets = new ArrayList<>();
        final List<Long> actuals = new ArrayList<>();
        FramePacer.AdpfSession sess = new FramePacer.AdpfSession() {
            @Override public void updateTargetWorkDuration(long nanos) { targets.add(nanos); }
            @Override public void reportActualWorkDuration(long nanos) { actuals.add(nanos); }
        };

        // 1. 20 Hz (50ms, topRate=120) touch -> wake -> IME wake (timeline still 50ms): stays 5.83ms, never 35ms.
        FramePacer.AdpfState st = new FramePacer.AdpfState();
        st.onSessionCreated(expectedPacedTarget, sess);
        targets.clear();
        actuals.clear();
        boolean boosted = st.beginTouchBoost(true, 1_000_000_000L, period50ms, 120f);
        st.wake(period50ms, 120f, false, true, 120f, false, sess);
        st.wake(period50ms, 120f, false, true, 120f, false, sess); // IME wakeHints() while timeline still 50ms
        boolean sc1 = boosted && st.boostActive
                && targets.equals(List.of(expectedTopTarget))
                && actuals.equals(List.of(expectedTopTarget, expectedTopTarget));

        // 2. Gesture ends (touching=false) on a system-capped 60 Hz (16.67ms) 120 Hz device: clears boost -> 11.67ms.
        targets.clear();
        actuals.clear();
        st.frameWorked(2_000_000L, 1_500_000L, 1_050_000_000L, period16ms, 120f, false, false, 120f, sess);
        boolean sc2 = !st.boostActive
                && targets.equals(List.of(expected60Target))
                && actuals.equals(List.of(2_000_000L));

        // 3. Rate lift transiently failed (pacedActive=true) while finger is still down (touching=true, 50ms):
        //    frameWorked keeps boostActive=true (5.83ms); once finger lifts (touching=false), clears boost -> 35ms.
        st.reset();
        st.onSessionCreated(expectedPacedTarget, sess);
        targets.clear();
        actuals.clear();
        st.beginTouchBoost(true, 2_000_000_000L, period50ms, 120f);
        st.frameWorked(3_000_000L, 1_000_000L, 2_010_000_000L, period50ms, 120f, true, true, 20f, sess);
        boolean keptWhileDown = st.boostActive && targets.equals(List.of(expectedTopTarget));
        targets.clear();
        st.frameWorked(3_000_000L, 1_000_000L, 2_020_000_000L, period50ms, 120f, true, false, 20f, sess);
        boolean clearedOnLift = !st.boostActive && targets.equals(List.of(expectedPacedTarget));
        boolean sc3 = keptWhileDown && clearedOnLift;

        // 4. Gesture ends and high-rate vote withdrawn (touching=false, rateSaid=0) even while period stays 50ms: clears boost.
        st.reset();
        st.onSessionCreated(expectedPacedTarget, sess);
        targets.clear();
        st.beginTouchBoost(true, 3_000_000_000L, period50ms, 120f);
        st.wake(period50ms, 120f, false, true, 120f, false, sess);
        targets.clear();
        st.frameWorked(2_000_000L, 1_000_000L, 3_100_000_000L, period50ms, 120f, false, false, 0f, sess);
        boolean sc4 = !st.boostActive && targets.equals(List.of(expectedPacedTarget));

        // 5. isStalePacedPeriod boundary matrix: {50ms, 33.3ms, 16.7ms, 8.3ms} x {120Hz, 90Hz, 60Hz, 0Hz}.
        boolean sc5 = FramePacer.isStalePacedPeriod(period50ms, 120f)
                && FramePacer.isStalePacedPeriod(period33ms, 120f)
                && !FramePacer.isStalePacedPeriod(period16ms, 120f)
                && !FramePacer.isStalePacedPeriod(period8ms, 120f)
                && FramePacer.isStalePacedPeriod(period50ms, 90f)
                && FramePacer.isStalePacedPeriod(period33ms, 90f)
                && !FramePacer.isStalePacedPeriod(period16ms, 90f)
                && !FramePacer.isStalePacedPeriod(period8ms, 90f)
                && FramePacer.isStalePacedPeriod(period50ms, 60f)
                && FramePacer.isStalePacedPeriod(period33ms, 60f)
                && !FramePacer.isStalePacedPeriod(period16ms, 60f)
                && !FramePacer.isStalePacedPeriod(period8ms, 60f)
                && !FramePacer.isStalePacedPeriod(period50ms, 0f)
                && !FramePacer.isStalePacedPeriod(period33ms, 0f)
                && !FramePacer.isStalePacedPeriod(period16ms, 0f)
                && !FramePacer.isStalePacedPeriod(period8ms, 0f);

        // 6. Fixed 120 Hz screen (8.33ms, topRate=120) with lastFrameWorked 50 ms ago (< 250 ms):
        //    beginTouchBoost(true) still returns true (bypasses 250 ms throttle) while keeping boostActive=false,
        //    and wake() reports expectedTopTarget (5.83ms) without clamping.
        st.reset();
        st.onSessionCreated(expectedTopTarget, sess);
        st.lastFrameWorkedNs = 4_000_000_000L;
        targets.clear();
        actuals.clear();
        boolean fixedWakeAllowed = st.beginTouchBoost(true, 4_050_000_000L, period8ms, 120f);
        st.wake(period8ms, 120f, false, true, 120f, false, sess);
        boolean sc6 = fixedWakeAllowed && !st.boostActive
                && targets.isEmpty()
                && actuals.equals(List.of(expectedTopTarget));

        check("AdpfState handles IME wake, 60 Hz cap, failed rate lift, vote release, stale matrix, and fixed-120 wake",
                sc1 && sc2 && sc3 && sc4 && sc5 && sc6,
                "sc1=" + sc1 + ", sc2=" + sc2 + ", sc3=" + sc3 + ", sc4=" + sc4 + ", sc5=" + sc5 + ", sc6=" + sc6);
    }

    /** 24. Picture-only redraw triggered from 20 Hz keeps picturedPaced even if posted recheckRate() lifts before takeRender(). */
    static void picturedPacedSurvivesEarlyRecheckCase() {
        Phone ph = new Phone(120, 3, true, 200_000);
        // Enter 20 Hz paced mode.
        long t1 = 12 * ph.period;
        ph.pacer.wantPacedFrame();
        ph.pacer.vsyncCame(t1, t1 + 2 * ph.period);
        FramePacer.Taken tkInit = ph.pacer.takeRender();
        FramePacer.Begun bInit = ph.pacer.begin(tkInit.vsyncAt, t1 + 200_000L, tkInit.external);
        ph.pacer.applyRate(false, false, bInit.following, 20f, bInit.externalDemand);
        ph.pacer.scheduleNext(false);
        boolean inPaced = ph.pacer.isPacedActive();

        // Picture arrives while paced: capture wasPaced, mark pictureActive, queue pictureFrame(wasPaced).
        boolean wasPaced = ph.pacer.isPacedActive();
        ph.pictureActive = true;
        ph.pacer.pictureFrame(wasPaced);
        // Simulate posted recheckRate() running on app thread BEFORE next vsync's frameOnApp().
        ph.pacer.recheckRate();
        boolean liftedEarly = !ph.pacer.isPacedActive() && ph.rate == 120f;

        // Next vsync arrives -> takeRender() still carries picturedPaced=true so transition frame is attributed.
        long t2 = 13 * ph.period;
        ph.pacer.vsyncCame(t2, t2 + 2 * ph.period);
        FramePacer.Taken tk1 = ph.pacer.takeRender();
        boolean pacedBefore1 = ph.pacer.isPacedActive();
        boolean ok1 = tk1.pictured && !tk1.app && tk1.picturedPaced && (pacedBefore1 || tk1.picturedPaced);

        // Subsequent normal picture redraw after exit must NOT inherit picturedPaced.
        ph.pacer.pictureFrame(ph.pacer.isPacedActive());
        long t3 = 14 * ph.period;
        ph.pacer.vsyncCame(t3, t3 + 2 * ph.period);
        FramePacer.Taken tk2 = ph.pacer.takeRender();
        boolean ok2 = tk2.pictured && !tk2.app && !tk2.picturedPaced;

        check("pictureFrame from 20 Hz retains picturedPaced across early recheckRate() and clears on next frame",
                inPaced && liftedEarly && ok1 && ok2,
                "inPaced=" + inPaced + ", liftedEarly=" + liftedEarly + ", ok1=" + ok1 + ", ok2=" + ok2);
    }

    /** 25. Perf-47: fireWake exact boundary across 60/90/120 Hz, pacedOnly false/true, LTPO 60->120 & 120->20, jitter, ahead, and postDelayed truncation. */
    static void fireWakeExactBoundaryCase() {
        // (a) Strict boundary (at - 0.49 ms, at - 0.25 ms, at - 1 ns => return 1, 0 renders; at == vsync & > at => return 2, 1 frame, now >= at)
        //     across 60/90/120 Hz and pacedOnly = false / true.
        double[] freqs = {60.0, 90.0, 120.0};
        boolean boundaryOk = true;
        for (double hz : freqs) {
            for (boolean pacedOnly : new boolean[] {false, true}) {
                Phone ph = new Phone(hz, 3, true, 200_000);
                double atMs = 200.0;
                long atNs = 200_000_000L;
                FramePacer.WakeReq req = ph.pacer.scheduleWake(atMs, pacedOnly);
                int r1 = ph.pacer.fireWake(req, atNs - 490_000L, atNs + 2 * ph.period);
                int r2 = ph.pacer.fireWake(req, atNs - 250_000L, atNs + 2 * ph.period);
                int r3 = ph.pacer.fireWake(req, atNs - 1L, atNs + 2 * ph.period);
                int reqsBefore = ph.renderRequests;
                boolean stillCurrent = ph.pacer.isWakeCurrent(req);
                int rExact = ph.pacer.fireWake(req, atNs, atNs + 2 * ph.period);
                int reqsAfter = ph.renderRequests;
                int rStale = ph.pacer.fireWake(req, atNs + ph.period, atNs + 3 * ph.period);
                FramePacer.Taken tk = ph.pacer.takeRender();
                FramePacer.Begun b = ph.pacer.begin(tk.vsyncAt, atNs + 100_000L, tk.external);
                boolean exactOk = r1 == 1 && r2 == 1 && r3 == 1 && reqsBefore == 0 && stillCurrent
                        && rExact == 2 && reqsAfter == 1 && rStale == 0 && b.now >= atMs;

                // First vsync strictly past atMs also fires once with now >= atMs.
                FramePacer.WakeReq req2 = ph.pacer.scheduleWake(atMs + 50.0, pacedOnly);
                long afterNs = 250_000_000L + 1_234_567L;
                int rPast = ph.pacer.fireWake(req2, afterNs, afterNs + 2 * ph.period);
                FramePacer.Taken tk2 = ph.pacer.takeRender();
                FramePacer.Begun b2 = ph.pacer.begin(tk2.vsyncAt, afterNs + 100_000L, tk2.external);
                boolean pastOk = rPast == 2 && b2.now >= atMs + 50.0;
                if (!exactOk || !pastOk) boundaryOk = false;
            }
        }

        // (b) LTPO 60 -> 120 Hz counterexample: framePeriod = 16.667 ms, T = 100 ms, at = 115 ms;
        //     actual next vsyncs at 108.333 ms (display switched to 120 Hz) and 116.667 ms.
        //     108.333 ms must NOT render (0 renders), 116.667 ms renders exactly 1 frame.
        Phone ltpoUp = new Phone(120, 3, true, 200_000);
        ltpoUp.pacer.framePeriod = 16_666_667L;
        FramePacer.WakeReq upReq = ltpoUp.pacer.scheduleWake(115.0, false);
        int r100 = ltpoUp.pacer.fireWake(upReq, 100_000_000L, 133_333_334L);
        int r108 = ltpoUp.pacer.fireWake(upReq, 108_333_333L, 125_000_000L);
        int rendersBeforeDue = ltpoUp.renderRequests;
        int r116 = ltpoUp.pacer.fireWake(upReq, 116_666_667L, 133_333_334L);
        boolean ltpo60To120Ok = r100 == 1 && r108 == 1 && rendersBeforeDue == 0
                && r116 == 2 && ltpoUp.renderRequests == 1 && ltpoUp.pacer.vsyncAt()[0] == 116_666_667L;

        // (c) LTPO 120 <-> 20 Hz switch: framePeriod = 50 ms, T = 100 ms, at = 140 ms;
        //     vsync at 100 ms (50 ms away) returns 1 (no pre-arming via framePeriod), 150 ms returns 2.
        Phone ltpoDown = new Phone(120, 3, true, 200_000);
        ltpoDown.pacer.framePeriod = 50_000_000L;
        FramePacer.WakeReq downReq = ltpoDown.pacer.scheduleWake(140.0, true);
        int d100 = ltpoDown.pacer.fireWake(downReq, 100_000_000L, 200_000_000L);
        int d139 = ltpoDown.pacer.fireWake(downReq, 139_600_000L, 239_600_000L);
        int dRendersBefore = ltpoDown.renderRequests;
        int d150 = ltpoDown.pacer.fireWake(downReq, 150_000_000L, 250_000_000L);
        boolean ltpo120To20Ok = d100 == 1 && d139 == 1 && dRendersBefore == 0
                && d150 == 2 && ltpoDown.renderRequests == 1;

        // (d) 120 Hz +/- 50 us jitter running 1 s steady clock (wakeAfter(100.0)): bounded 130-vsync simulation,
        //     asserting every vsync before firstDueNs returns 1 with 0 renders, and firstDueNs returns 2 with
        //     +1 renderRequest and begin(...).now >= targetMs.
        Phone jitter = new Phone(120, 3, true, 200_000);
        long[] vsyncGrid = new long[130];
        for (int i = 0; i < vsyncGrid.length; i++) {
            long idx = 13L + i;
            long jitterNs = ((idx % 3) - 1) * 50_000L; // -50us, 0, +50us
            vsyncGrid[i] = idx * jitter.period + jitterNs;
        }
        double baseMs = 100.0;
        int steps = 10;
        boolean jitterOk = true;
        int cursor = 0;
        for (int s = 0; s < steps; s++) {
            double targetMs = baseMs + (s + 1) * 100.0;
            // Independently find the first vsync in the bounded grid with vNs / 1e6 >= targetMs.
            int firstDueIdx = -1;
            for (int k = cursor; k < vsyncGrid.length; k++) {
                if (vsyncGrid[k] / 1e6 >= targetMs) {
                    firstDueIdx = k;
                    break;
                }
            }
            if (firstDueIdx < 0) {
                jitterOk = false;
                break;
            }
            FramePacer.WakeReq req = jitter.pacer.scheduleWake(targetMs, false);
            int prevRenders = jitter.renderRequests;
            for (int k = cursor; k < firstDueIdx; k++) {
                long vNs = vsyncGrid[k];
                int res = jitter.pacer.fireWake(req, vNs, vNs + 2 * jitter.period);
                if (res != 1 || jitter.renderRequests != prevRenders) jitterOk = false;
            }
            long dueNs = vsyncGrid[firstDueIdx];
            int dueRes = jitter.pacer.fireWake(req, dueNs, dueNs + 2 * jitter.period);
            if (dueRes != 2 || jitter.renderRequests != prevRenders + 1) jitterOk = false;
            FramePacer.Taken tk = jitter.pacer.takeRender();
            FramePacer.Begun b = jitter.pacer.begin(tk.vsyncAt, dueNs + 100_000L, tk.external);
            if (!tk.app || b.now < targetMs) jitterOk = false;
            cursor = firstDueIdx + 1;
        }

        // (e) ahead == true when fireWake(req, T < at) returns 1 must NOT steal current vsync.
        Phone aheadPh = new Phone(120, 3, true, 200_000);
        long tAhead = 12 * aheadPh.period;
        aheadPh.pacer.vsyncCame(tAhead, tAhead + 2 * aheadPh.period); // sets ahead = true (no appWanted)
        FramePacer.WakeReq aheadReq = aheadPh.pacer.scheduleWake(tAhead / 1e6 + 0.3, false);
        int rAheadEarly = aheadPh.pacer.fireWake(aheadReq, tAhead, tAhead + 2 * aheadPh.period);
        boolean aheadNoSteal = rAheadEarly == 1 && aheadPh.renderRequests == 0 && aheadPh.pacer.isWakeCurrent(aheadReq);
        long tNext = 13 * aheadPh.period;
        int rAheadDue = aheadPh.pacer.fireWake(aheadReq, tNext, tNext + 2 * aheadPh.period);
        boolean aheadOk = aheadNoSteal && rAheadDue == 2 && aheadPh.renderRequests == 1;

        // (f) Token replacement, same-deadline paced -> external upgrade, same-T dual callback order,
        //     and postDelayed integer-ms truncation boundary (lead truncated down by < 1 ms).
        Phone edge = new Phone(120, 3, true, 200_000);
        FramePacer.WakeReq w1 = edge.pacer.scheduleWake(300.0, true);
        // Same-deadline upgrade paced -> external mutates w1 in place and returns null.
        FramePacer.WakeReq wUpgrade = edge.pacer.scheduleWake(300.0, false);
        // Earlier deadline replaces w1.
        FramePacer.WakeReq wEarlier = edge.pacer.scheduleWake(290.0, false);
        int staleW1 = edge.pacer.fireWake(w1, 290_000_000L, 306_666_666L);
        // postDelayed integer-ms truncation: e.g. at = 290.8 ms, callback wakes at vsync 290.0 ms (< 290.8) -> returns 1,
        // then next vsync 298.333 ms (>= 290.8) -> returns 2.
        FramePacer.WakeReq truncReq = edge.pacer.scheduleWake(289.8, false);
        int truncBefore = edge.pacer.fireWake(truncReq, 289_000_000L, 305_666_666L);
        int truncAt = edge.pacer.fireWake(truncReq, 290_000_000L, 306_666_666L);
        // Same-T dual callback order: second fireWake at same T returns 0 (stale).
        int truncDup = edge.pacer.fireWake(truncReq, 290_000_000L, 306_666_666L);
        boolean edgeOk = w1 != null && wUpgrade == null && !w1.isPacedOnly()
                && wEarlier != null && staleW1 == 0
                && truncBefore == 1 && truncAt == 2 && truncDup == 0;

        check("fireWake exact boundary across 60/90/120 Hz, LTPO 60->120 & 120->20, jitter, ahead, and truncation",
                boundaryOk && ltpo60To120Ok && ltpo120To20Ok && jitterOk && aheadOk && edgeOk,
                "boundary=" + boundaryOk + ", ltpo60To120=" + ltpo60To120Ok + ", ltpo120To20=" + ltpo120To20Ok
                        + ", jitter=" + jitterOk + ", ahead=" + aheadOk + ", edge=" + edgeOk);
    }

    static void resumeContinuityBoundaryCase() {
        // (1a) Old vsyncAt=1000ms dispatched before 600s pause; after resume, stale/system render arrives first,
        //      requests more=true, then new vsync arrives: both frames report late == 0, and a 3rd frame with a
        //      real continuous drop reports late > 0.
        Phone ph1 = new Phone(60, 3, true, 200_000);
        long t0 = 1_000_000_000L; // 1000 ms
        ph1.pacer.wantFrame();
        ph1.pacer.vsyncCame(t0, t0 + ph1.period);
        FramePacer.Taken tk0 = ph1.pacer.takeRender();
        FramePacer.Begun b0 = ph1.pacer.begin(tk0.vsyncAt, t0 + 100_000L, tk0.external, tk0.continuityGen);
        ph1.pacer.ended(true, false, b0.following, 0f, b0.externalDemand);
        // Dispatch next old vsync (1016.67ms) right before pause
        long tOld = t0 + ph1.period;
        ph1.pacer.vsyncCame(tOld, tOld + ph1.period);
        // Pause & resume 600s later
        ph1.pacer.resetContinuity(0L);
        long tResume = t0 + 600_000_000_000L;
        ph1.pacer.resetContinuity(tResume);
        // Simulate stale render (ONE systemFrameNeeded or pre-resume at=[tOld, tOld+period])
        FramePacer.Taken tkStale = ph1.pacer.takeRender();
        FramePacer.Begun b1 = ph1.pacer.begin(new long[] {tOld, tOld + ph1.period}, tResume + 100_000L,
                tkStale.external, tkStale.continuityGen);
        ph1.pacer.ended(true, false, b1.following, 0f, b1.externalDemand);
        // New vsync arrives after resume
        long tNew1 = tResume + ph1.period;
        ph1.pacer.vsyncCame(tNew1, tNew1 + ph1.period);
        FramePacer.Taken tkNew1 = ph1.pacer.takeRender();
        FramePacer.Begun b2 = ph1.pacer.begin(tkNew1.vsyncAt, tNew1 + 100_000L, tkNew1.external, tkNew1.continuityGen);
        ph1.pacer.ended(true, false, b2.following, 0f, b2.externalDemand);
        // 3rd frame has a real 2-frame drop (3 periods after tNew1) -> late > 0
        long tNew3 = tNew1 + 3 * ph1.period;
        ph1.pacer.vsyncCame(tNew3, tNew3 + ph1.period);
        FramePacer.Taken tkNew3 = ph1.pacer.takeRender();
        FramePacer.Begun b3 = ph1.pacer.begin(tkNew3.vsyncAt, tNew3 + 100_000L, tkNew3.external, tkNew3.continuityGen);
        boolean case1a = b1.vsync == 0L && b1.late == 0.0 && b2.late == 0.0 && b3.late > 0.0;

        // (1b) New vsync arrives first after resume, then takeRender(): first frame has late == 0.
        Phone ph2 = new Phone(60, 3, true, 200_000);
        ph2.pacer.wantFrame();
        ph2.pacer.vsyncCame(t0, t0 + ph2.period);
        FramePacer.Taken p2k0 = ph2.pacer.takeRender();
        FramePacer.Begun p2b0 = ph2.pacer.begin(p2k0.vsyncAt, t0 + 100_000L, p2k0.external, p2k0.continuityGen);
        ph2.pacer.ended(true, false, p2b0.following, 0f, p2b0.externalDemand);
        ph2.pacer.resetContinuity(0L);
        ph2.pacer.resetContinuity(tResume);
        ph2.pacer.wantFrame();
        ph2.pacer.vsyncCame(tNew1, tNew1 + ph2.period);
        FramePacer.Taken p2k1 = ph2.pacer.takeRender();
        FramePacer.Begun p2b1 = ph2.pacer.begin(p2k1.vsyncAt, tNew1 + 100_000L, p2k1.external, p2k1.continuityGen);
        boolean case1b = p2k1.app && p2b1.late == 0.0 && p2b1.vsync == tNew1;

        // (2) surfaceDestroyed alone (resetContinuity(0L)) with stale vsync injected before surfaceCreated
        //     (resetContinuity(tResume) 600s later): first two frames have late == 0, 3rd real drop reports late > 0.
        Phone ph3 = new Phone(60, 3, true, 200_000);
        ph3.pacer.wantFrame();
        ph3.pacer.vsyncCame(t0, t0 + ph3.period);
        FramePacer.Taken p3k0 = ph3.pacer.takeRender();
        FramePacer.Begun p3b0 = ph3.pacer.begin(p3k0.vsyncAt, t0 + 100_000L, p3k0.external, p3k0.continuityGen);
        ph3.pacer.ended(true, false, p3b0.following, 0f, p3b0.externalDemand);
        ph3.pacer.resetContinuity(0L);
        // Stale Choreographer callback arrives before surfaceCreated 600s later
        ph3.pacer.vsyncCame(t0 + ph3.period, t0 + 2 * ph3.period);
        ph3.pacer.resetContinuity(tResume);
        FramePacer.Taken p3k1 = ph3.pacer.takeRender();
        FramePacer.Begun p3b1 = ph3.pacer.begin(p3k1.vsyncAt, tResume, p3k1.external, p3k1.continuityGen);
        ph3.pacer.ended(true, false, p3b1.following, 0f, p3b1.externalDemand);
        ph3.pacer.vsyncCame(tNew1, tNew1 + ph3.period);
        FramePacer.Taken p3k2 = ph3.pacer.takeRender();
        FramePacer.Begun p3b2 = ph3.pacer.begin(p3k2.vsyncAt, tNew1 + 100_000L, p3k2.external, p3k2.continuityGen);
        ph3.pacer.ended(true, false, p3b2.following, 0f, p3b2.externalDemand);
        ph3.pacer.vsyncCame(tNew3, tNew3 + ph3.period);
        FramePacer.Taken p3k3 = ph3.pacer.takeRender();
        FramePacer.Begun p3b3 = ph3.pacer.begin(p3k3.vsyncAt, tNew3 + 100_000L, p3k3.external, p3k3.continuityGen);
        boolean case2 = p3b1.vsync == 0L && p3b1.late == 0.0 && p3b2.late == 0.0 && p3b3.late > 0.0;

        // (3) Fast pause -> resume does NOT drop an existing scheduled WakeReq.
        Phone ph4 = new Phone(60, 3, true, 200_000);
        FramePacer.WakeReq wake = ph4.pacer.scheduleWake(2000.0, false);
        ph4.pacer.resetContinuity(0L);
        ph4.pacer.resetContinuity(1_500_000_000L);
        boolean stillCurrent = ph4.pacer.isWakeCurrent(wake);
        int fired = ph4.pacer.fireWake(wake, 2_000_000_000L, 2_016_666_667L);
        boolean case3 = wake != null && stillCurrent && fired == 2;

        check("resume continuity boundary clears stale vsync/late without dropping pending wakes",
                case1a && case1b && case2 && case3,
                "case1a=" + case1a + ", case1b=" + case1b + ", case2=" + case2 + ", case3=" + case3);
    }

    static void imeDeferredResetContinuityNoDeadlockCase() {
        // (a) setImeMoving(true) -> Choreographer callback arrives and defers -> inside onInsets (before flush runs),
        //     surfaceDestroyed triggers resetContinuity(0L) + setImeMoving(false) -> next beat calls wantFrame():
        //     must clear wanted and deliver renders (fails with renders=0 without deferredFromVsync wanted cleanup).
        Phone ph = new Phone(60, 3, true, 200_000);
        ph.app = steady(1.0, 1.0, -1);
        ph.onMain = true;
        ph.pacer.setImeMoving(true);
        ph.onInsets = () -> {
            ph.onInsets = null;
            ph.pacer.resetContinuity(0L);
            ph.pacer.setImeMoving(false);
        };
        ph.runUntil(ph.period);
        int beforeRenders = ph.renderRequests;
        ph.main(ph.period + 1, ph.pacer::wantFrame);
        ph.runUntil(10 * ph.period);
        boolean noDeadlockA = ph.renderRequests > beforeRenders;

        // (b) deferredWakeApp=true during imeMoving -> resetContinuity(0L) + setImeMoving(false):
        //     must preserve appWanted + externalWanted, re-post vsync, and render without deadlock.
        Phone ph2 = new Phone(60, 3, true, 200_000);
        ph2.app = steady(1.0, 1.0, -1);
        ph2.pacer.setImeMoving(true);
        long tWake = 5 * ph2.period;
        ph2.pacer.wakeFrameNow(tWake, tWake + ph2.period, false);
        int rendersBeforeB = ph2.renderRequests;
        ph2.pacer.resetContinuity(0L);
        ph2.pacer.setImeMoving(false);
        boolean preservedWanted = ph2.pacer.appWanted.get() && ph2.pacer.externalWanted.get();
        ph2.runUntil(12 * ph2.period);
        boolean noDeadlockB = preservedWanted && ph2.renderRequests > rendersBeforeB;

        check("resetContinuity during imeMoving clears deferred wanted lock and preserves deferredWakeApp",
                noDeadlockA && noDeadlockB,
                "noDeadlockA=" + noDeadlockA + " (renders=" + (ph.renderRequests - beforeRenders)
                        + "), noDeadlockB=" + noDeadlockB + " (preserved=" + preservedWanted
                        + ", renders=" + (ph2.renderRequests - rendersBeforeB) + ")");
    }

    /**
     * Regression: frameNow() writes wall-clock nanoTime into lastAppDispatchedVsyncNs when deferredVsync==false.
     * If the sole in-flight Choreographer callback then arrives with a latched vsync timestamp t <= now (both
     * within framePeriod/2 via handleDuplicateVsyncLocked and >= framePeriod/2 via dispatchVsyncLocked), the active
     * callback must still clear wanted so subsequent typing wantFrame() calls never deadlock permanently.
     */
    static void frameNowWallClockDoesNotDeadlockWantedCase() {
        // (a) now - t < framePeriod / 2 (120 Hz: 1 ms late -> handleDuplicateVsyncLocked path):
        // frameNow() runs with deferredVsync==false at t12+1ms (writing wall-clock t12+1ms into
        // lastAppDispatchedVsyncNs while wanted==false), then setImeMoving(true) arms the sole postVsync with
        // wantedAfterVsyncNs = t12+1ms, and Choreographer delivers that callback at latched t12 (delta 1ms < period/2).
        Phone phA = new Phone(120, 3, true, 200_000);
        phA.app = steady(1.0, 1.0, -1);
        long t12 = 12 * phA.period;
        phA.main(t12 + 1_000_000L, () -> {
            phA.pacer.frameNow();
            phA.pacer.setImeMoving(true);
        });
        phA.main(t12 + 1_500_000L, () -> {
            phA.lastVsyncAt = t12;
            List<Runnable> cbs = phA.nextVsync;
            phA.nextVsync = new ArrayList<>();
            for (Runnable r : cbs) r.run();
            phA.pacer.setImeMoving(false);
        });
        phA.main(14 * phA.period, phA.pacer::wantFrame);
        phA.main(16 * phA.period, phA.pacer::wantFrame);
        phA.main(18 * phA.period, phA.pacer::wantFrame);
        phA.runUntil(22 * phA.period);
        boolean okA = phA.drawn.size() == 4;

        // (b) now - t >= framePeriod / 2 (120 Hz: 5 ms late -> dispatchVsyncLocked path)
        Phone phB = new Phone(120, 3, true, 200_000);
        phB.app = steady(1.0, 1.0, -1);
        phB.main(t12 + 5_000_000L, phB.pacer::frameNow); // lastAppDispatchedVsyncNs = t12 + 5ms
        phB.main(t12 + 6_500_000L, phB.pacer::wantFrame); // arms sole postVsync with wantedAfterVsyncNs = t12 + 5ms
        phB.main(t12 + 7_000_000L, () -> {
            phB.lastVsyncAt = t12;
            List<Runnable> cbs = phB.nextVsync;
            phB.nextVsync = new ArrayList<>();
            for (Runnable r : cbs) r.run();
        });
        phB.main(14 * phB.period, phB.pacer::wantFrame);
        phB.main(16 * phB.period, phB.pacer::wantFrame);
        phB.main(18 * phB.period, phB.pacer::wantFrame);
        phB.runUntil(22 * phB.period);
        boolean okB = phB.drawn.size() >= 4;

        check("frameNow wall-clock timestamp + latched vsync t <= now does not permanently deadlock wanted",
                okA && okB, "drawnA=" + phA.drawn.size() + "/4, drawnB=" + phB.drawn.size() + "/>=4");
    }

    /**
     * Regression: wantFrame() called during CALLBACK_INPUT when lastAppDispatchedVsyncNs == T, followed by
     * Choreographer delivering that sole posted callback in the same doFrame(T) (t == T), must clear wanted
     * and re-post for T+1 instead of permanently deadlocking all future frames.
     */
    static void sameVsyncCallbackInputDoesNotDeadlockWantedCase() {
        Phone ph = new Phone(120, 3, true, 200_000);
        ph.app = steady(0.5, 0.5, -1);
        long t = 12 * ph.period;
        // Frame 0 already dispatched for vsync T and completed before input arrives
        ph.main(t, () -> ph.pacer.wakeFrameNow(t, t + 2 * ph.period, false));
        // Input during same vsync T calls wantFrame() -> posts sole Choreographer callback
        ph.main(t + 1_500_000L, ph.pacer::wantFrame);
        // Choreographer delivers that posted callback at the same timestamp t == T
        ph.main(t + 1_600_000L, () -> {
            ph.lastVsyncAt = t;
            List<Runnable> cbs = ph.nextVsync;
            ph.nextVsync = new ArrayList<>();
            for (Runnable r : cbs) r.run();
        });
        // Subsequent keystroke at T+3
        ph.main(t + 3 * ph.period, ph.pacer::wantFrame);
        ph.runUntil(t + 6 * ph.period);
        check("same-vsync CALLBACK_INPUT->CALLBACK_ANIMATION delivery at t == T re-posts T+1 without deadlock",
                ph.drawn.size() == 3, "drawn=" + ph.drawn.size() + "/3");
    }

    /**
     * Regression: resetContinuity() with an in-flight non-deferred postVsync must clear wanted, re-post if demand
     * exists, and ignore stale pre-reset callbacks so post-resume frames never deadlock.
     */
    static void resetContinuityClearsInFlightWantedCase() {
        // (a) In-flight callback lost across resetContinuity: demand must still render and subsequent wantFrame works
        Phone phA = new Phone(120, 3, true, 200_000);
        phA.app = steady(1.0, 1.0, -1);
        long t12 = 12 * phA.period;
        phA.main(t12 + 1_000_000L, phA.pacer::wantFrame);
        phA.main(t12 + 2_000_000L, () -> {
            phA.nextVsync.clear(); // simulate pre-pause callback never delivered
            phA.pacer.resetContinuity(0L);
            phA.pacer.resetContinuity(13 * phA.period);
        });
        phA.main(16 * phA.period, phA.pacer::wantFrame);
        phA.runUntil(20 * phA.period);
        boolean okA = phA.drawn.size() >= 2;

        // (b) Stale pre-reset callback arrives AFTER resetContinuity re-armed a new callback: must be ignored
        //     without clearing the active callback's wanted slot or triggering a duplicate postVsync.
        Phone phB = new Phone(120, 3, true, 200_000);
        phB.app = steady(1.0, 1.0, -1);
        final List<Runnable> stale = new ArrayList<>();
        final int[] postsAfterStaleDelta = {-1};
        phB.main(t12 + 1_000_000L, () -> {
            phB.pacer.wantFrame();
            stale.addAll(phB.nextVsync);
            phB.nextVsync.clear();
        });
        phB.main(t12 + 2_000_000L, () -> {
            phB.pacer.resetContinuity(0L);
            phB.pacer.resetContinuity(13 * phB.period);
        });
        phB.main(t12 + 3_000_000L, () -> {
            int before = phB.vsyncPosts;
            phB.lastVsyncAt = t12;
            for (Runnable r : stale) r.run();
            phB.pacer.wantFrame(); // must see active callback still wanted -> 0 extra postVsync
            postsAfterStaleDelta[0] = phB.vsyncPosts - before;
        });
        phB.main(16 * phB.period, phB.pacer::wantFrame);
        phB.runUntil(20 * phB.period);
        boolean okB = postsAfterStaleDelta[0] == 0 && phB.drawn.size() == 2
                && phB.drawn.get(0)[0] >= (13 * phB.period) / 1e6 - 0.01;

        check("resetContinuity clears in-flight wanted and ignores stale pre-reset vsync callbacks",
                okA && okB, "drawnA=" + phA.drawn.size() + "/>=2, drawnB=" + phB.drawn.size()
                        + "/2 (stalePostsDelta=" + postsAfterStaleDelta[0] + ")");
    }

    /**
     * Regression: FrameScheduler.ask() must sample nanoTime() inside lock and reject both stale (age >= period)
     * and negative-age (now < vsyncAt[0]) ahead slots, preserving demand and re-posting a fresh vsync.
     */
    static void askReadsNanoTimeInsideLockAndRejectsStaleOrNegativeAheadCase() {
        // (a) Stale ahead (age >= period): must NOT render immediately; must re-post vsync and render on T+1.
        Phone phStale = new Phone(120, 3, true, 200_000);
        phStale.app = steady(0.5, 0.5, -1);
        long t0 = 12 * phStale.period;
        final int[] staleReqs = {-1}, stalePosts = {-1};
        phStale.main(t0, () -> phStale.pacer.vsyncCame(t0, t0 + 2 * phStale.period));
        phStale.main(t0 + phStale.period + 1_000_000L, () -> {
            int req0 = phStale.renderRequests, post0 = phStale.vsyncPosts;
            phStale.pacer.wantFrame();
            staleReqs[0] = phStale.renderRequests - req0;
            stalePosts[0] = phStale.vsyncPosts - post0;
        });
        phStale.runUntil(t0 + 4 * phStale.period);
        boolean okStale = staleReqs[0] == 0 && stalePosts[0] == 1 && phStale.drawn.size() == 1;

        // (b) Negative age (now < vsyncAt[0]): must NOT render immediately; must re-post vsync and render cleanly.
        final long[] clock = {15 * 8_333_333L};
        final int[] negReqs = {0}, negPosts = {0};
        FramePacer negPacer = new FramePacer(new FramePacer.Platform() {
            @Override public long nanoTime() { return clock[0]; }
            @Override public boolean onMain() { return true; }
            @Override public void postMain(Runnable r) { r.run(); }
            @Override public void postVsync() { negPosts[0]++; }
            @Override public void postVsync(long gen) { negPosts[0]++; }
            @Override public void atNextVsyncOnDrawing(Runnable r) {}
            @Override public void requestRender() { negReqs[0]++; }
            @Override public boolean setRate(float rate) { return true; }
            @Override public boolean typing() { return false; }
        });
        negPacer.framePeriod = 8_333_333L;
        long futureVsync = clock[0] + 2_000_000L; // vsyncAt[0] > nanoTime() -> negative age
        negPacer.vsyncCame(futureVsync, futureVsync + 2 * negPacer.framePeriod);
        negPacer.wantFrame();
        boolean okNeg = negReqs[0] == 0 && negPosts[0] == 1 && negPacer.appWanted.get();

        // (c) Deterministic single-thread lock-holding proof: both ask() (when ahead == true) and frameNow()
        //     must sample Platform.nanoTime() while holding FrameScheduler's lock (Thread.holdsLock(lock) == true).
        final int[] nanoCalls = {0};
        final boolean[] allHeldLock = {true};
        final FramePacer[] lockPacerRef = new FramePacer[1];
        final long[] lockClock = {100_000_000L};
        lockPacerRef[0] = new FramePacer(new FramePacer.Platform() {
            @Override public long nanoTime() {
                nanoCalls[0]++;
                if (!lockPacerRef[0].scheduler.holdsLockForTest()) {
                    allHeldLock[0] = false;
                }
                return lockClock[0];
            }
            @Override public boolean onMain() { return true; }
            @Override public void postMain(Runnable r) {}
            @Override public void postVsync() {}
            @Override public void postVsync(long gen) {}
            @Override public void atNextVsyncOnDrawing(Runnable r) {}
            @Override public void requestRender() {}
            @Override public boolean setRate(float rate) { return true; }
            @Override public boolean typing() { return false; }
        });
        lockPacerRef[0].framePeriod = 8_333_333L;
        // Drive ask() with ahead == true:
        lockPacerRef[0].vsyncCame(lockClock[0], lockClock[0] + 2 * lockPacerRef[0].framePeriod);
        int beforeAsk = nanoCalls[0];
        lockPacerRef[0].wantFrame();
        int askNanoCalls = nanoCalls[0] - beforeAsk;
        // Drive frameNow():
        int beforeFrameNow = nanoCalls[0];
        lockPacerRef[0].frameNow();
        int frameNowNanoCalls = nanoCalls[0] - beforeFrameNow;
        boolean okLockOrder = askNanoCalls >= 1 && frameNowNanoCalls >= 1 && allHeldLock[0];

        check("ask() samples nanoTime() inside lock and rejects stale or negative-age ahead",
                okStale && okNeg && okLockOrder,
                "stale=" + okStale + " (reqs=" + staleReqs[0] + ", posts=" + stalePosts[0] + ", drawn=" + phStale.drawn.size()
                        + "), neg=" + okNeg + " (reqs=" + negReqs[0] + ", posts=" + negPosts[0]
                        + "), lockOrder=" + okLockOrder + " (askCalls=" + askNanoCalls
                        + ", frameNowCalls=" + frameNowNanoCalls + ", allHeld=" + allHeldLock[0] + ")");
    }

    /**
     * Regression: monotonic per-frame dispatchToken across vsyncCame, ahead claim, wakeFrameNow, frameNow,
     * wantImmediateFrame, and resetContinuity; backward/out-of-order timestamps fail open without deadlock.
     */
    static void dispatchTokenMonotonicAndBackwardVsyncFailOpenCase() {
        Phone ph = new Phone(120, 3, true, 200_000);
        ph.onMain = true;
        long t1 = 12 * ph.period;
        long t2 = 13 * ph.period;
        long t3 = 14 * ph.period;
        long tBack = 10 * ph.period; // strictly earlier than t1..t3

        // 1. Normal vsyncCame dispatch -> token1 > 0
        ph.now = t1;
        ph.pacer.wantFrame();
        ph.pacer.vsyncCame(t1, t1 + 2 * ph.period);
        FramePacer.Taken tk1 = ph.pacer.takeRender();

        // 2. Ahead claim via ask() -> token2 > token1; same-beat duplicate fireWake deduplicates & lifts via token
        ph.now = t2;
        ph.pacer.vsyncCame(t2, t2 + 2 * ph.period); // sets aheadBeatSeq
        ph.pacer.wantPacedFrame(); // claims ahead
        FramePacer.Taken tk2 = ph.pacer.takeRender();
        FramePacer.WakeReq extWake = ph.pacer.scheduleWake(t2 / 1e6, false);
        int reqsBeforeDup = ph.renderRequests;
        ph.pacer.fireWake(extWake, t2, t2 + 2 * ph.period);
        boolean dupNoRender = ph.renderRequests == reqsBeforeDup;
        boolean extConsumedForT2 = ph.pacer.scheduler.consumeExternalForCurrentFrame();
        boolean extConsumedOnce = !ph.pacer.scheduler.consumeExternalForCurrentFrame();

        // 3. frameNow() without deferredVsync -> token3 > token2; same-beat latched vsyncCame deduplicates & re-posts
        ph.now = t3 + 1_000_000L;
        ph.pacer.frameNow();
        FramePacer.Taken tk3 = ph.pacer.takeRender();
        ph.pacer.wantFrame();
        long activeGen = ph.pacer.scheduler.activeVsyncGen();
        int postsBeforeSameBeat = ph.vsyncPosts;
        ph.pacer.vsyncCame(t3, t3 + 2 * ph.period, activeGen);
        boolean sameBeatReposted = ph.vsyncPosts == postsBeforeSameBeat + 1
                && ph.pacer.scheduler.activeVsyncGen() != 0L
                && ph.pacer.scheduler.activeVsyncGen() != activeGen
                && !ph.pacer.scheduler.isAppDispatched();

        // 4. Backward/regressed timestamp on the newly posted gen -> fails open, renders cleanly, token4 > token3
        long rearmedGen = ph.pacer.scheduler.activeVsyncGen();
        ph.pacer.vsyncCame(tBack, tBack + 2 * ph.period, rearmedGen);
        FramePacer.Taken tk4 = ph.pacer.takeRender();
        boolean backwardDispatched = tk4.app && ph.pacer.scheduler.activeVsyncGen() == 0L;

        // 5. wantImmediateFrame + resetContinuity keep dispatchToken strictly monotonic
        ph.pacer.wantImmediateFrame();
        FramePacer.Taken tk5 = ph.pacer.takeRender();
        ph.pacer.resetContinuity(t3 + 5 * ph.period);
        long tAfter = t3 + 6 * ph.period;
        ph.now = tAfter;
        ph.pacer.wantFrame();
        ph.pacer.vsyncCame(tAfter, tAfter + 2 * ph.period);
        FramePacer.Taken tk6 = ph.pacer.takeRender();

        boolean monotonic = tk1.app && tk2.app && tk3.app && tk4.app && tk5.app && tk6.app
                && tk1.dispatchToken > 0L
                && tk2.dispatchToken > tk1.dispatchToken
                && tk3.dispatchToken > tk2.dispatchToken
                && tk4.dispatchToken > tk3.dispatchToken
                && tk5.dispatchToken > tk4.dispatchToken
                && tk6.dispatchToken > tk5.dispatchToken;

        check("dispatchToken is strictly monotonic across all dispatch paths and backward vsync fails open",
                monotonic && dupNoRender && extConsumedForT2 && extConsumedOnce && sameBeatReposted && backwardDispatched,
                "tokens=[" + tk1.dispatchToken + "," + tk2.dispatchToken + "," + tk3.dispatchToken
                        + "," + tk4.dispatchToken + "," + tk5.dispatchToken + "," + tk6.dispatchToken
                        + "], dupNoRender=" + dupNoRender + ", extConsumed=" + extConsumedForT2 + "/" + extConsumedOnce
                        + ", sameBeatReposted=" + sameBeatReposted + ", backwardDispatched=" + backwardDispatched);
    }

    /**
     * Regression: wantImmediateFrame() mid-frame after wall-clock frameNow() must NOT clear
     * appDispatchedFromWallClock, so a same-beat latched vsyncCame(T, activeGen) still deduplicates
     * without requesting an extra render or regressing vsyncAt, and re-posts a fresh generation.
     */
    static void wantImmediateFramePreservesFrameNowWallClockDedupCase() {
        Phone ph = new Phone(120, 3, true, 200_000);
        ph.onMain = true;
        long t = 12 * ph.period;
        long wallNow = t + 1_000_000L; // 1 ms after latched T (< period / 2)

        ph.now = wallNow;
        ph.pacer.frameNow();
        FramePacer.Taken tk1 = ph.pacer.takeRender();

        ph.pacer.wantImmediateFrame();
        FramePacer.Taken tk2 = ph.pacer.takeRender();
        FramePacer.Begun b2 = ph.pacer.begin(tk2.vsyncAt, wallNow + 200_000L, tk2.external, tk2.continuityGen);
        ph.pacer.ended(true, false, b2.following, 0f, b2.externalDemand);

        long activeGen = ph.pacer.scheduler.activeVsyncGen();
        int rendersBefore = ph.renderRequests;
        int postsBefore = ph.vsyncPosts;
        ph.pacer.vsyncCame(t, t + 2 * ph.period, activeGen);
        long rearmedGen = ph.pacer.scheduler.activeVsyncGen();

        boolean noExtraRender = ph.renderRequests == rendersBefore && !ph.pacer.scheduler.isAppDispatched();
        boolean reposted = ph.vsyncPosts == postsBefore + 1 && rearmedGen != 0L && rearmedGen != activeGen;
        boolean vsyncNotRegressed = ph.pacer.vsyncAt()[0] == wallNow;
        boolean monotonicTokens = tk1.app && tk2.app && tk1.dispatchToken > 0L && tk2.dispatchToken > tk1.dispatchToken;

        check("wantImmediateFrame after frameNow preserves wall-clock same-beat dedup and re-posts fresh gen",
                noExtraRender && reposted && vsyncNotRegressed && monotonicTokens,
                "noExtraRender=" + noExtraRender + ", reposted=" + reposted
                        + " (activeGen=" + activeGen + "->" + rearmedGen + "), vsyncAt0=" + ph.pacer.vsyncAt()[0]
                        + "/" + wallNow + ", tokens=" + tk1.dispatchToken + "->" + tk2.dispatchToken);
    }

    /** 33. Early paced exit (ACTION_DOWN / typing / recheckRate) and stale LTPO periods keep paced timing for swap sleep stripping. */
    static void pacedExitAndStaleLtpoTimingCase() {
        Phone ph = new Phone(120, 3, true, 200_000);
        ph.ltpo = true;
        // Enter 20 Hz paced mode.
        ph.pacer.applyRate(false, false, false, 20f, false);
        boolean enteredPaced = ph.pacer.isPacedActive() && !ph.pacer.consumePacedExit();

        // Touch down calls sayRate(true) BEFORE frameOnApp(): pacedActive flips false, but consumePacedExit() is true once.
        ph.pacer.sayRate(true);
        boolean touchExit = !ph.pacer.isPacedActive()
                && ph.pacer.consumePacedExit()
                && !ph.pacer.consumePacedExit();

        // Re-enter paced mode (the highest said let go first: a paced step keeps it its second), then exit via
        // typingChanged(): consumePacedExit() is true once.
        boolean heldOnPacedStep = !ph.pacer.applyRate(false, false, false, 20f, false) && ph.rate == 120f;
        ph.pacer.sayRate(false);
        ph.pacer.applyRate(false, false, false, 20f, false);
        ph.typing = true;
        ph.pacer.typed();
        ph.pacer.typingChanged();
        boolean typingExit = !ph.pacer.isPacedActive()
                && ph.pacer.consumePacedExit()
                && !ph.pacer.consumePacedExit();
        ph.typing = false;

        // Re-enter paced mode, then exit via recheckRate() on settling: consumePacedExit() is true once.
        ph.pacer.sayRate(false);
        ph.pacer.applyRate(false, false, false, 20f, false);
        ph.glSettling = true;
        ph.pacer.recheckRate();
        boolean recheckExit = !ph.pacer.isPacedActive()
                && ph.pacer.consumePacedExit()
                && !ph.pacer.consumePacedExit();
        ph.glSettling = false;

        // Exiting a non-paced high-rate vote (120 -> 0) must NOT set pacedExitPending.
        ph.pacer.sayRate(true);
        ph.pacer.sayRate(false);
        boolean nonPacedNoFlag = !ph.pacer.consumePacedExit();

        // surfaceReset() clears any pending paced exit flag.
        ph.pacer.applyRate(false, false, false, 20f, false);
        ph.pacer.sayRate(true);
        ph.pacer.surfaceReset();
        boolean resetClears = !ph.pacer.consumePacedExit();

        // isPacedTiming: true for explicit paced or stale LTPO (50ms / 33ms on 120Hz), false for interactive 60/90/120Hz.
        boolean timingMatrix = FramePacer.isPacedTiming(true, 8_333_333L, 120f)
                && FramePacer.isPacedTiming(false, 50_000_000L, 120f)
                && FramePacer.isPacedTiming(false, 33_333_333L, 120f)
                && !FramePacer.isPacedTiming(false, 16_666_667L, 120f)
                && !FramePacer.isPacedTiming(false, 8_333_333L, 120f)
                && !FramePacer.isPacedTiming(false, 16_666_667L, 60f)
                && FramePacer.isPacedTiming(false, 50_000_000L, 60f);

        check("paced exit and stale LTPO period preserve paced GL timing without masking interactive 60/120Hz swaps",
                enteredPaced && touchExit && heldOnPacedStep && typingExit && recheckExit && nonPacedNoFlag && resetClears
                        && timingMatrix,
                "entered=" + enteredPaced + ", touch=" + touchExit + ", held=" + heldOnPacedStep + ", typing=" + typingExit
                        + ", recheck=" + recheckExit + ", nonPaced=" + nonPacedNoFlag
                        + ", reset=" + resetClears + ", matrix=" + timingMatrix);
    }

    private static void solidGlassWake() {
        Phone ph = new Phone(60, 3, true, 0);
        class View extends FramePacer.SolidWake {
            int context = 4, gen = 7, requests, posts, callbacks;
            boolean active = true;

            @Override void postDelayed(Runnable wake, long delayMs) {
                posts++;
                ph.main(ph.now + delayMs * 1_000_000L, () -> { callbacks++; wake.run(); });
            }

            @Override int currentContext() { return context; }
            @Override int currentGeneration() { return gen; }
            @Override void requestIfActive() { if (active) requests++; }
        }
        View v = new View();
        int started = FramePacer.SolidWake.STARTED;
        // Native opened at 0. Java saw it 100 ms later. A new native window starts before the
        // first callback runs, less than 15 seconds after the first Java notification.
        ph.runUntil(100_000_000L);
        v.onError(2 | started, 4, 7);
        v.onError(1, 4, 7);
        v.onError(2, 4, 7);
        check("one immediate request and one timer for repeated errors", v.requests == 1 && v.posts == 1, "");
        ph.runUntil(15_010_000_000L);
        v.onError(1 | started, 4, 7);
        check("second native window immediately requests its own frame", v.requests == 2 && v.posts == 2, "");
        ph.runUntil(30_009_999_999L);
        check("old callback runs without waking or cancelling the new window", v.requests == 2 && v.callbacks == 1, "");
        ph.runUntil(30_100_000_000L);
        check("second expiry still requests a frame on an idle view", v.requests == 3 && v.callbacks == 2, "");

        v.onError(2 | started, 4, 7);
        v.gen++;
        ph.runUntil(46_000_000_000L);
        check("detached generation cannot wake a view", v.requests == 4, "");
        v.onError(2 | started, 4, 8);
        v.context++;
        ph.runUntil(62_000_000_000L);
        check("replaced context cannot wake a view", v.requests == 5, "");
        v.onError(2 | started, 5, 8);
        v.gen++;
        v.resume(v.gen);
        ph.runUntil(78_000_000_000L);
        check("reattached view keeps its original context's expiry", v.requests == 7 && v.posts == 5, "");
        v.onError(2 | started, 5, 9);
        v.active = false;
        ph.runUntil(94_000_000_000L);
        check("expiry does not request a frame while paused", v.requests == 8, "");
    }

    static void adpfResumeCase() {
        FramePacer.AdpfState st = new FramePacer.AdpfState();
        List<String> sessions = new ArrayList<>();
        ArrayDeque<Runnable> logic = new ArrayDeque<>();
        Runnable ready = () -> logic.add(() -> {
            int[] tids = st.changedThreads(false, 11, true);
            if (tids != null) sessions.add(java.util.Arrays.toString(tids));
        });
        if (st.surfaceReady(22, false)) ready.run();
        logic.remove().run();
        // Surface destroyed, pause closes the session, resume precedes the preserved surface.
        st.reset();
        st.beginResumeBoost();
        sessions.add(java.util.Arrays.toString(st.changedThreads(false, 11, false)));
        if (st.surfaceReady(22, false)) ready.run();
        logic.remove().run();
        if (st.surfaceReady(22, true)) ready.run(); // resize only
        boolean quiet = logic.isEmpty();
        if (st.surfaceReady(33, true)) ready.run();
        logic.remove().run();
        check("ADPF rejoins GL on preserved surface and replaces a changed GL thread without touch",
                quiet && sessions.equals(List.of("[11, 22]", "[11]", "[11, 22]", "[11, 33]")),
                sessions.toString());
        st.reset();
        List<String> one = new ArrayList<>();
        Runnable direct = () -> one.add(java.util.Arrays.toString(st.changedThreads(true, 0, true)));
        if (st.surfaceReady(44, false)) direct.run();
        if (st.surfaceReady(55, true)) direct.run();
        check("ONE tracks only the current GL thread", one.equals(List.of("[44]", "[55]")), one.toString());

        List<Long> targets = new ArrayList<>();
        List<Long> actuals = new ArrayList<>();
        FramePacer.AdpfSession session = new FramePacer.AdpfSession() {
            public void updateTargetWorkDuration(long ns) { targets.add(ns); }
            public void reportActualWorkDuration(long ns) { actuals.add(ns); }
        };
        for (long period : new long[] {50_000_000L, 16_666_667L, 8_333_333L}) {
            st.reset();
            targets.clear();
            actuals.clear();
            st.beginResumeBoost();
            long normal = period * 7 / 10;
            long first = period == 50_000_000L ? 5_833_333L : normal;
            long hint = first + first / 4;
            long target = st.targetNanos(period, 120f, true, false, 0f);
            boolean created = st.onSessionCreated(target, session);
            st.wake(period, 120f, true, false, 0f, created, session);
            st.onSessionCreated(target, session); // GL joins before the first real frame
            st.wake(period, 120f, true, false, 0f, false, session);
            st.frameWorked(2_000_000L, 3_000_000L, 100_000_000L, period, 120f, true, false, 0f, session);
            st.wake(period, 120f, true, false, 0f, false, session);
            check("Resume hint once per session, measured work and normal target after first frame " + period,
                    target == first && st.hintTarget == normal && !st.boostActive
                    && targets.equals(first == normal ? List.of() : List.of(normal))
                    && actuals.equals(List.of(hint, hint, first, 3_000_000L, normal)),
                    "targets=" + targets + " actuals=" + actuals);
        }
    }

    static void asyncAdpfSessionCase() {
        final ArrayDeque<Runnable> queue = new ArrayDeque<>();
        final java.util.concurrent.Executor exec = queue::add;
        final Runnable drainAll = () -> {
            while (!queue.isEmpty()) queue.poll().run();
        };

        // 1. Ordering: updateTargetWorkDuration is always delivered before reportActualWorkDuration.
        final List<String> log1 = new ArrayList<>();
        FrameTelemetry.AsyncAdpfSession s1 = new FrameTelemetry.AsyncAdpfSession(new FrameTelemetry.AdpfSession() {
            @Override public void updateTargetWorkDuration(long nanos) { log1.add("target:" + nanos); }
            @Override public void reportActualWorkDuration(long nanos) { log1.add("actual:" + nanos); }
        }, null, exec);
        s1.reportActualWorkDuration(4_000_000L);
        s1.updateTargetWorkDuration(5_833_333L);
        int queued1 = queue.size();
        drainAll.run();
        boolean sc1 = queued1 == 1
                && log1.equals(List.of("target:5833333", "actual:4000000"));

        // 2. Coalescing: 3ms, 9ms, 4ms reported before drain -> single reportActualWorkDuration(9ms).
        final List<Long> targets2 = new ArrayList<>();
        final List<Long> actuals2 = new ArrayList<>();
        FrameTelemetry.AsyncAdpfSession s2 = new FrameTelemetry.AsyncAdpfSession(new FrameTelemetry.AdpfSession() {
            @Override public void updateTargetWorkDuration(long nanos) { targets2.add(nanos); }
            @Override public void reportActualWorkDuration(long nanos) { actuals2.add(nanos); }
        }, null, exec);
        s2.updateTargetWorkDuration(11_666_666L);
        s2.updateTargetWorkDuration(5_833_333L);
        s2.reportActualWorkDuration(3_000_000L);
        s2.reportActualWorkDuration(9_000_000L);
        s2.reportActualWorkDuration(4_000_000L);
        int queued2 = queue.size();
        drainAll.run();
        boolean sc2 = queued2 == 1
                && targets2.equals(List.of(5_833_333L))
                && actuals2.equals(List.of(9_000_000L));

        // 3. Lock-free recheck: new reports arriving while drain() is running are not lost.
        final List<String> log3 = new ArrayList<>();
        final FrameTelemetry.AsyncAdpfSession[] ref3 = new FrameTelemetry.AsyncAdpfSession[1];
        ref3[0] = new FrameTelemetry.AsyncAdpfSession(new FrameTelemetry.AdpfSession() {
            boolean injected;
            @Override public void updateTargetWorkDuration(long nanos) { log3.add("target:" + nanos); }
            @Override public void reportActualWorkDuration(long nanos) {
                log3.add("actual:" + nanos);
                if (!injected) {
                    injected = true;
                    ref3[0].updateTargetWorkDuration(11_666_666L);
                    ref3[0].reportActualWorkDuration(7_000_000L);
                    ref3[0].reportActualWorkDuration(2_000_000L);
                }
            }
        }, null, exec);
        ref3[0].reportActualWorkDuration(5_000_000L);
        int queued3 = queue.size();
        drainAll.run();
        boolean sc3 = queued3 == 1
                && log3.equals(List.of("actual:5000000", "target:11666666", "actual:7000000"));

        // 4a. Safe close before drain: discards pending values, ignores subsequent reports, runs onClose once.
        final List<String> log4a = new ArrayList<>();
        FrameTelemetry.AsyncAdpfSession s4a = new FrameTelemetry.AsyncAdpfSession(new FrameTelemetry.AdpfSession() {
            @Override public void updateTargetWorkDuration(long nanos) { log4a.add("target:" + nanos); }
            @Override public void reportActualWorkDuration(long nanos) { log4a.add("actual:" + nanos); }
        }, () -> log4a.add("close"), exec);
        s4a.updateTargetWorkDuration(5_833_333L);
        s4a.reportActualWorkDuration(6_000_000L);
        s4a.close();
        s4a.updateTargetWorkDuration(11_666_666L);
        s4a.reportActualWorkDuration(8_000_000L);
        s4a.close();
        drainAll.run();
        boolean sc4a = log4a.equals(List.of("close"));

        // 4b. Safe close during in-flight drain: stops further delegate calls and runs onClose strictly after.
        final List<String> log4b = new ArrayList<>();
        final FrameTelemetry.AsyncAdpfSession[] ref4b = new FrameTelemetry.AsyncAdpfSession[1];
        ref4b[0] = new FrameTelemetry.AsyncAdpfSession(new FrameTelemetry.AdpfSession() {
            @Override public void updateTargetWorkDuration(long nanos) {
                log4b.add("target:" + nanos);
                ref4b[0].close();
                ref4b[0].reportActualWorkDuration(9_000_000L);
            }
            @Override public void reportActualWorkDuration(long nanos) {
                log4b.add("actual:" + nanos);
            }
        }, () -> log4b.add("close"), exec);
        ref4b[0].updateTargetWorkDuration(5_833_333L);
        ref4b[0].reportActualWorkDuration(4_000_000L);
        drainAll.run();
        boolean sc4b = log4b.equals(List.of("target:5833333", "close"));

        check("AsyncAdpfSession preserves target-before-actual order, coalesces max actual, rechecks mid-drain, and closes without use-after-close",
                sc1 && sc2 && sc3 && sc4a && sc4b,
                "sc1=" + sc1 + " " + log1 + ", sc2=" + sc2 + " t=" + targets2 + " a=" + actuals2
                        + ", sc3=" + sc3 + " " + log3 + ", sc4a=" + sc4a + " " + log4a
                        + ", sc4b=" + sc4b + " " + log4b);
    }

    /** Host self-drive advances the telemetry clock so the next app frame never steps backward. */
    private static void drivenAtMonotonicCase() {
        FrameTelemetry t = new FrameTelemetry();
        FramePacer.Begun f0 = t.begin(new long[] {100_000_000L, 116_666_667L}, 100_000_000L, true, 0L, 16_666_667L, null);
        t.noteDrivenAt(250.5);
        FramePacer.Begun f1 = t.begin(new long[] {200_000_000L, 216_666_667L}, 200_000_000L, true, 0L, 16_666_667L, null);
        FramePacer.Begun f2 = t.begin(new long[] {266_666_667L, 283_333_333L}, 266_666_667L, true, 0L, 16_666_667L, null);
        check("drivenAtMonotonicCase",
                f0.now == 100.0 && f1.now == 250.5 && f2.now > 266.0,
                "f0=" + f0.now + " f1=" + f1.now + " f2=" + f2.now);
    }

    /** A vsync's deadline kept with the shows of the same timeline, by every way a frame's vsync is said (PresentTracker's). */
    static void deadlineWithItsShowsCase() {
        FramePacer.Platform p = (FramePacer.Platform) java.lang.reflect.Proxy.newProxyInstance(
                FramePacerTest.class.getClassLoader(), new Class<?>[] {FramePacer.Platform.class}, (o, m, a) -> {
                    Class<?> r = m.getReturnType();
                    if (m.isDefault()) return java.lang.reflect.InvocationHandler.invokeDefault(o, m, a);
                    return r == boolean.class ? (Object) false : r == long.class ? (Object) 77L : r == int.class
                            ? (Object) 0 : r == float.class ? (Object) 0f : r == double.class ? (Object) 0.0 : null;
                });
        StringBuilder bad = new StringBuilder();
        java.util.function.BiConsumer<FrameScheduler, long[]> is = (s, want) -> {
            if (!java.util.Arrays.equals(s.vsyncAt(), want)) {
                bad.append(java.util.Arrays.toString(want)).append(" was ")
                        .append(java.util.Arrays.toString(s.vsyncAt())).append("; ");
            }
        };
        java.util.function.Supplier<FrameScheduler> made = () -> new FrameScheduler(p, () -> 8_333_333L, () -> 0L);
        FrameScheduler s = made.get();
        s.vsyncCame(1_000, 1_020, 1_015, 0);
        is.accept(s, new long[] {1_000, 1_020, 1_015});
        s.resetContinuity(null);
        is.accept(s, new long[] {0, 0, 0});
        // a wake with no timeline, the vsync's callback after it; and a wake after the vsync's
        s = made.get();
        s.wakeFrameNow(2_000, 0, 0, false);
        is.accept(s, new long[] {2_000, 0, 0});
        s.vsyncCame(2_000, 2_020, 2_015, 0);
        is.accept(s, new long[] {2_000, 2_020, 2_015});
        s = made.get();
        s.vsyncCame(3_000, 3_020, 3_015, 0);
        s.wakeFrameNow(3_000, 0, 0, false);
        is.accept(s, new long[] {3_000, 3_020, 3_015});
        s.wakeFrameNow(4_000, 4_020, 4_015, false);
        is.accept(s, new long[] {4_000, 4_020, 4_015});
        FramePacer.WakeReq req = s.scheduleWake(0, false);
        s.fireWake(req, 5_000, 5_020, 5_015);
        is.accept(s, new long[] {5_000, 5_020, 5_015});
        // the keyboard moving: kept, then taken by its own frame, by a wake, or let go as it stops
        s = made.get();
        s.setImeMoving(true);
        s.vsyncCame(6_000, 6_020, 6_015, 0);
        s.frameNow();
        is.accept(s, new long[] {6_000, 6_020, 6_015});
        s.wakeFrameNow(7_000, 7_020, 7_015, false);
        s.setImeMoving(false);
        is.accept(s, new long[] {7_000, 7_020, 7_015});
        s = made.get();
        s.setImeMoving(true);
        s.vsyncCame(8_000, 0, 0, 0);
        s.wakeFrameNow(8_000, 8_020, 8_015, false);
        s.setImeMoving(false);
        is.accept(s, new long[] {8_000, 8_020, 8_015});
        s.frameNow();
        is.accept(s, new long[] {77, 0, 0});
        // a wake come late, at the next vsync: its timeline is not the kept vsync's
        s = made.get();
        s.setImeMoving(true);
        s.vsyncCame(8_100, 0, 0, 0);
        s.wakeFrameNow(8_200, 8_220, 8_215, false);
        s.setImeMoving(false);
        is.accept(s, new long[] {8_100, 0, 0});
        FramePacer.Begun b = new FrameTelemetry().begin(new long[] {9_000, 9_020, 9_015}, 9_001, false, 0, 8_333_333L, null);
        FramePacer.Begun none = new FrameTelemetry().begin(new long[] {0, 0, 0}, 9_001, false, 0, 8_333_333L, null);
        if (b.deadline != 9_015 || b.shows != 9_020 || none.deadline != 0) bad.append("begun ").append(b.deadline);
        check("a vsync's deadline stays with the shows of its own timeline", bad.length() == 0, bad.toString());
    }

    /** Picture-only demand does not steal a kept-ahead vsync beat from an imminent interactive app frame. */
    static void pictureFrameDoesNotStealAheadBeatFromAppCase() {
        Phone ph = new Phone(120, 3, true, 200_000);
        long t = 12 * ph.period;
        long shows = t + 2 * ph.period;
        final FramePacer.Taken[] taken = new FramePacer.Taken[1];
        final int[] rendersAfterPicture = new int[1];
        ph.main(t - ph.period / 2, () -> {
            ph.nextVsync.add(() -> {
                // 1) vsyncCame with no pending demand keeps beat t as aheadBeatSeq.
                ph.pacer.vsyncCame(t, shows);
                // 2) Camera/video pictureFrame() arrives before the touch move: must NOT steal aheadBeatSeq.
                ph.pacer.pictureFrame();
                rendersAfterPicture[0] = ph.renderRequests;
                // 3) Touch move calls wantFrame() on the same beat: must claim aheadBeatSeq and latch picture together.
                ph.pacer.wantFrame();
                taken[0] = ph.pacer.takeRender();
                ph.renderRequested = false;
            });
        });
        ph.runUntil(t + 3 * ph.period);
        boolean ok = rendersAfterPicture[0] == 0
                && taken[0] != null
                && taken[0].app
                && taken[0].pictured
                && taken[0].vsyncAt[0] == t
                && taken[0].vsyncAt[1] == shows;
        check("pictureFrame does not steal aheadBeatSeq from imminent app frame",
                ok, "rendersAfterPicture=" + rendersAfterPicture[0]
                        + ", app=" + (taken[0] != null && taken[0].app)
                        + ", pictured=" + (taken[0] != null && taken[0].pictured)
                        + ", vsync=" + (taken[0] != null ? taken[0].vsyncAt[0] : -1));
    }

    public static void main(String[] args) throws IOException {
        deadlineWithItsShowsCase();
        solidGlassWake();
        adpfResumeCase();
        asyncAdpfSessionCase();
        motionCase("a motion of 1 ms CPU and 1 ms GPU a frame shows a new frame at every refresh", 1, 1, true);
        motionCase("a motion of 0.5 ms CPU and 7 ms GPU a frame (the GPU under a refresh) shows a new frame at every refresh", 0.5, 7, true);
        motionCase("the same, a driver whose swap does not wait for the GPU", 0.5, 7, false);
        motionCase("a motion of 6 ms CPU and 1 ms GPU a frame shows a new frame at every refresh", 6, 1, true);
        typingCase();
        typingBurstPacedCase();
        typingBurstIdleCase();
        typingBurstSurfaceResetCase();
        typingKeyCase();
        rateAfterMotion();
        pacedCase();
        frameNowAfterPictureCase();
        imeWarmupRateCase();
        imeMovingWithAnimationCoalescesCase();
        imeMovingWithoutProgressFallsBackCase();
        frameNowDoesNotDuplicatePendingVsyncCase();
        imeMovingPureSlideKeepsTimelineCase();
        idleExternalFramesSayNoRateCase();
        paced20FixedScreenCase();
        paced20LtpoScreenCase();
        isolatedPacedUpdatesCase(false);
        isolatedPacedUpdatesCase(true);
        pacedExternalBurstLiftsCase();
        pacedNonPacedActiveLiftsCase();
        streamingBurstsKeepHighRateCase();
        pacedEveryVsyncCountdownRunsOutCase();
        motionRateReleasesWithNativeViewAnimatingCase();
        pacedStopExitsLowRateCase();
        surfaceResetInvalidatesStillForCase();
        displayChangedRevotesCase();
        setRateFailureRetryCase();
        wakeReqAtomicMergeCase();
        wakeFrameNowSameVsyncNoDuplicateCase();
        sameVsyncExternalAfterBeginBeforeEndedCase();
        wakeReqConcurrentUpgradeNoDuplicateCase();
        aheadClaimedThenSameVsyncFireWakeCase();
        pictureUpgradedThenSameVsyncFireWakeCase();
        imeFlushAtomicWithPendingPictureCase();
        imeMovingFireWakeCoalescesCase();
        wantFrameBetweenTakeAndBeginPreservesExternalCase();
        oneModeFlushStalePictureDoesNotDoubleDrawCase();
        duplicateVsyncAtSameTDoesNotStallNextFrameCase();
        wantImmediateFrameClearsAheadForNextFrameCase();
        sameVsyncFireWakeAfterAskAheadDoesNotDoublePostCase();
        wantFrameBeforeFireWakeAtSameTDoesNotDoublePostCase();
        applyRateScheduleNextEquivalenceCase();
        cpuDeltaAndGlWorkNanosCase();
        adpfTargetNanosAndTouchBoostCase();
        picturedPacedSurvivesEarlyRecheckCase();
        fireWakeExactBoundaryCase();
        resumeContinuityBoundaryCase();
        imeDeferredResetContinuityNoDeadlockCase();
        frameNowWallClockDoesNotDeadlockWantedCase();
        sameVsyncCallbackInputDoesNotDeadlockWantedCase();
        resetContinuityClearsInFlightWantedCase();
        askReadsNanoTimeInsideLockAndRejectsStaleOrNegativeAheadCase();
        dispatchTokenMonotonicAndBackwardVsyncFailOpenCase();
        wantImmediateFramePreservesFrameNowWallClockDedupCase();
        pacedExitAndStaleLtpoTimingCase();
        drivenAtMonotonicCase();
        pictureFrameDoesNotStealAheadBeatFromAppCase();
        if (args.length > 0) {
            replay(args[0], 1);
            replay(args[0], 7);
        }
        if (failures > 0) {
            System.out.println(failures + " failed");
            System.exit(1);
        }
    }
}
