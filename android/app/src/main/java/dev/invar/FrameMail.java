package dev.invar;

import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.List;

/**
 * What MBView's two threads hand each other, under its lock (this object): the frame waiting (the newest the app's
 * thread made and the GL thread has not drawn), the GL thread's queue, and what is let go once the screen no longer
 * shows what used it. Its state alone, no Android: android/mail/FrameMailTest.java runs it on a plain JVM
 * (scripts/framemail_test.sh).
 *
 * <ul>
 *   <li>A frame handed over (handOver) while the one before still waits takes its place (the native frames: android_host.c,
 *   frame_mail.h), its glyphs after the other's, the other's latency run's events its own; the one whose place it took,
 *   never on the screen, counted (takeDropped).
 *   <li>What the app asks of the GL context (task) is numbered among the frames: done before the frame handed over after
 *   it is drawn, after the one handed over before it.
 *   <li>What lets go of what a frame draws (retire: a picture's texture, a native view's, a stream's) is done only once
 *   a frame made after it was asked is drawn on the screen: the frame kept until then (drawn again as a native view's
 *   picture changes, or as the surface asks) still draws it. A frame taken for a read back (takeForSync) is not on the
 *   screen until the next drawn.
 *   <li>A GL context made anew (contextMade) has none of the glyphs a frame made before it put in the atlases: the
 *   frame waiting is let go, and those the app's thread hands over till it was told (contextTold, after it let go of
 *   what it kept of the old atlas) too; none of them counts as a frame made for the new context (awaitFresh).
 * </ul>
 */
final class FrameMail<G> {
    /** What it asks of the rest: the native frame waiting, the latency run, the glyphs. */
    interface Frames<G> {
        /** The frame made handed over (Native.publish): whether there was one. */
        boolean publish();

        /** Whether the most recent successful {@link #publish()} carried at least one 3D op. */
        default boolean lastPublishedHad3d() { return false; }

        /**
         * Whether the frame made shows nothing new (Native.quiet, a latency run, a picture asked of it or a shot never):
         * said to differ nowhere, nothing waiting, the surface showing the frame kept whole.
         */
        boolean quiet();

        /** The frame made let go, not handed over (Native.dropMade): nothing drawn, no swap. */
        void dropMade();

        /** The frame pending taken (Native.take): to be drawn, or only read back. */
        boolean take(boolean shown);

        /** The frame pending let go undrawn (Native.dropPending). */
        void dropPending();

        /** The frame handed over counted in a latency run (Latency.frameBuilt): its number, -1 none. */
        int built();

        /** Frame {@code from} of a latency run never drawn, {@code to} drawn in its place (Latency.merged). */
        void merged(int from, int to);

        /** The picture asked of the frame handed over (MBText.takeFrameName): null none. */
        String frameName();

        /** Glyphs of a frame let go undrawn: their pictures let go. */
        void dropped(List<G> glyphs);

        /** What a task threw, said (GL thread). */
        void failed(RuntimeException e);
    }

    /** What the GL thread took to draw (take) or to read back (takeForSync). */
    static final class Taken<G> {
        /** A frame taken (else the one kept drawn again). */
        boolean took;
        /** The frame kept was owed a drawing (a native view's picture changed, or it was taken for a read back). */
        boolean redraw;
        /** Its number among the tasks: those before it done first. */
        long seq = -1;
        /** When it is to be shown (FramePacer's), 0 none said. */
        long shows;
        /** The glyphs to put in the atlases before it is drawn. */
        ArrayList<G> glyphs;
        private int atlasVersion;
        private boolean nonWindowSync;
        /** The picture asked of it (MBText.refFrame), null none. */
        String ref;
        /** Its frame of a latency run, -1 none. */
        int lat = -1;
        /** Whether this frame was handed over under an active low-rate paced vote. */
        boolean paced;
        /** How the app's frame taken was made (PresentTracker's), null for the frame kept drawn again or none said. */
        Motion motion;
        /**
         * Frames that showed nothing new were let go (no swap) since the frame taken before it: what the screen showed
         * stood still on purpose, the refreshes between not this one's to miss (PresentTracker, unchained).
         */
        boolean afterQuiet;
        /** Whether it took the place of one still waiting, never drawn, since the frame taken before it (PresentTracker). */
        boolean replaced;
        /** Done once it is drawn: what the frames it took the place of on the screen no longer use. */
        final ArrayList<Runnable> retire = new ArrayList<>();
        /** Set when taking this frame cleared a paused 3D backlog so the logic thread should wake. */
        boolean wakeForBacklog;
    }

    /**
     * How the app's thread made a frame, for what the screen then does with it (PresentTracker): part of an interaction
     * ({@code active}: what it said moves on, the hand moving what it holds, a finger down), asking for the next vsync
     * ({@code askedNext}), drawn at the vsync after the frame before's ({@code following}), made under the low-rate
     * vote itself ({@code paced}: the vote now, not the one it is leaving; Taken.paced is wider, for the GL's timing),
     * its continuity, the display's frame (ns) and top rate as it was made, and the rate of the display's mode as last
     * read ({@code displayModeHz}, Display.getRefreshRate(); 0 not known); its vsync and its timeline's deadline (ns; 0
     * not said), only for why it came late.
     */
    static final class Motion {
        final boolean active, askedNext, following, paced, voteTop, settling;
        final long continuityGen, periodNs, vsyncNs, deadlineNs;
        final float topRate, displayModeHz;

        Motion(boolean active, boolean askedNext, boolean following, boolean paced, long continuityGen, long periodNs,
               float topRate) {
            this(active, askedNext, following, paced, continuityGen, periodNs, topRate, false, false);
        }

        Motion(boolean active, boolean askedNext, boolean following, boolean paced, long continuityGen, long periodNs,
               float topRate, boolean voteTop, boolean settling) {
            this(active, askedNext, following, paced, continuityGen, periodNs, topRate, voteTop, settling, 0f);
        }

        Motion(boolean active, boolean askedNext, boolean following, boolean paced, long continuityGen, long periodNs,
               float topRate, boolean voteTop, boolean settling, float displayModeHz) {
            this(active, askedNext, following, paced, continuityGen, periodNs, topRate, voteTop, settling, displayModeHz,
                    0L, 0L);
        }

        Motion(boolean active, boolean askedNext, boolean following, boolean paced, long continuityGen, long periodNs,
               float topRate, boolean voteTop, boolean settling, float displayModeHz, long vsyncNs, long deadlineNs) {
            this.vsyncNs = vsyncNs;
            this.deadlineNs = deadlineNs;
            this.displayModeHz = displayModeHz;
            this.voteTop = voteTop;
            this.settling = settling;
            this.active = active;
            this.askedNext = askedNext;
            this.following = following;
            this.paced = paced;
            this.continuityGen = continuityGen;
            this.periodNs = periodNs;
            this.topRate = topRate;
        }
    }

    private static final class Task {
        final long seq;
        final Runnable r;
        /** Only makes a texture no frame before it draws (texture): may be done early. */
        final boolean texture;

        Task(long seq, Runnable r, boolean texture) {
            this.seq = seq;
            this.r = r;
            this.texture = texture;
        }
    }

    private final Frames<G> f;

    FrameMail(Frames<G> f) {
        this.f = f;
    }

    // the number of each task and frame handed over; the frame pending's (-1: none), its glyphs, when it is shown, the
    // picture asked of it, its frame of a latency run
    private long seq;
    private final ArrayDeque<Task> tasks = new ArrayDeque<>();
    private long pendingSeq = -1;
    private ArrayList<G> pendingGlyphs = new ArrayList<>();
    // The app can already be making the next frame when the GL thread loses an atlas. Only a frame begun
    // after the loss can have laid out its glyphs at the new stride.
    private volatile int atlasVersion;
    private int buildingAtlas, pendingAtlas;
    private volatile boolean atlasRetry;
    private boolean retrySpent, degraded; // GL thread, including intermediate layer flushes
    private long pendingShows;
    private String pendingRef;
    private int pendingLat = -1;
    private boolean pendingPaced;
    private Motion pendingMotion;
    // frames let go as showing nothing new since the last handed over (its afterQuiet), and in all
    private boolean quietSince, pendingAfterQuiet;
    // the frame waiting took the place of one never drawn
    private boolean pendingReplaced;
    private long quiet;
    // the frame kept owed a drawing, when it is shown then, the picture asked of it, its frame of a latency run
    private boolean redrawOwed;
    private long redrawShows;
    private String redrawRef;
    private int redrawLat = -1;
    private boolean redrawPaced;
    // what is let go once a frame made after it is shown: asked since the last frame handed over; with the frames
    // handed over and not drawn; owed the next drawn (the frame that no longer uses it taken for a read back)
    private ArrayList<Runnable> retiring = new ArrayList<>();
    private ArrayList<Runnable> pendingRetire = new ArrayList<>();
    private ArrayList<Runnable> owedRetire = new ArrayList<>();
    // the GL context's count (GL thread), and the one the app's thread was told of
    private long contextGen, appGen;
    /** How many frames the app's thread made for the context now (handed over or not: one that presents nothing too). */
    private long made;
    /** How many frames handed over took the place of one still waiting, never drawn, since takeDropped last read. */
    private int dropped;
    /** Set while the view is pausing or its surface is being destroyed so awaitFresh never blocks onPause/surfaceDestroyed. */
    private boolean waitCancelled;
    /** The app's thread waits for something it asked of the GL thread (glAsked), and awaitFresh did not look since. */
    private boolean glAsked;
    /** Max published frames carrying 3D work waiting for GL take() before pausing new app frames. */
    static final int MAX_PENDING_3D_FRAMES = 2;
    private int pending3dFrames;
    private boolean backlogWakePending;

    // ---- the app's thread ----

    /** {@code r} on the GL thread's queue, after the frames handed over before it, before those handed over after. */
    synchronized void task(Runnable r) {
        tasks.add(new Task(++seq, r, false));
    }

    /**
     * As {@link #task}, of what only makes a texture that no frame handed over before it draws (an icon's): done before
     * the frame that draws it, and for a read back that waits on it (runForRead).
     */
    synchronized void texture(Runnable r) {
        tasks.add(new Task(++seq, r, true));
    }

    /** {@code r} done on the GL thread once a frame handed over after it is drawn on the screen (retire, above). */
    synchronized void retire(Runnable r) {
        retiring.add(r);
    }

    /**
     * The frame the app made handed over (as it ends), to be shown at {@code shows}, with the glyphs it put in the
     * atlases ({@code placed}: taken, the list cleared) and its {@code paced} ownership: whether it presented one, to
     * be drawn. {@code pendingPaced} is overwritten per frame (like {@code pendingShows}, never ORed) so an undrawn
     * paced frame replaced by a newer interactive frame never masks real GPU backpressure; {@link MBView} passes
     * {@code pacedBefore || pacedNow} to cover the single-frame asynchronous transition entering or leaving 20 Hz.
     */
    synchronized boolean handOver(long shows, List<G> placed, boolean paced) {
        return handOver(shows, placed, paced, null, false);
    }

    /**
     * Whether a frame the app made may be let go as showing nothing new, as far as its view can say (the rest is
     * {@link Frames#quiet}): no native view's picture came with it ({@code pictured}: a picture changes no part the app
     * says differs, and only a frame drawn puts it on the surface, NativeViews.latch), and the view's own drawing is the
     * one set up ({@code mine == setUp}, never 0) and the last drawn on the surface ({@code drawnBy}): MainActivity's view
     * and an OverActivity's each draw in a GL context of their own, and what one drew says nothing of what the other's
     * surface shows.
     */
    static boolean mayQuiet(boolean pictured, int mine, int setUp, int drawnBy) {
        return !pictured && mine != 0 && mine == setUp && drawnBy == mine;
    }

    /**
     * As {@link #handOver(long, List, boolean)}, with how it was made ({@code motion}, null none said): the frame's own,
     * never what the one whose place it took said (like {@code shows}).
     */
    synchronized boolean handOver(long shows, List<G> placed, boolean paced, Motion motion) {
        return handOver(shows, placed, paced, motion, false);
    }

    /**
     * As {@link #handOver(long, List, boolean, Motion)}, let go instead where it shows nothing new and its view says it
     * may ({@code mayQuiet}: {@link #mayQuiet}).
     */
    synchronized boolean handOver(long shows, List<G> placed, boolean paced, Motion motion, boolean mayQuiet) {
        if (appGen != contextGen) {
            // (made before the app's thread was told of the GL context now: its glyphs are in an atlas gone)
            if (f.publish()) f.dropPending();
            f.dropped(new ArrayList<>(placed));
            placed.clear();
            return false;
        }
        made++;
        // (a new surface's GL thread waiting for the app's frame: awaitFresh, whether or not this one presented)
        notifyAll();
        // A frame that shows nothing new (said to differ nowhere, the surface showing the frame kept whole) let go, never
        // handed over, so nothing is drawn or swapped for it: only where its view says it may (no native view's picture
        // with it, its drawing the one set up and the last drawn: mayQuiet) and nothing else rides on a frame drawn (a
        // frame waiting, the frame kept owed a drawing, the GL context's tasks, glyphs to put in the atlases, what is let
        // go once a frame is shown), which then draws it as any.
        if (mayQuiet && !atlasRetry && pendingSeq < 0 && !redrawOwed && tasks.isEmpty() && placed.isEmpty()
                && pendingGlyphs.isEmpty() && retiring.isEmpty() && pendingRetire.isEmpty() && f.quiet()) {
            f.dropMade();
            quiet++;
            quietSince = true;
            return false;
        }
        if (!f.publish()) return false;
        if (f.lastPublishedHad3d()) pending3dFrames++;
        int lat = f.built();
        // (the frame waiting, never drawn: its place taken by this one)
        if (pendingSeq >= 0) {
            dropped++;
            pendingReplaced = true;
        }
        if (pendingLat >= 0) {
            if (lat >= 0) f.merged(pendingLat, lat);
            else lat = pendingLat;
        }
        pendingSeq = ++seq;
        pendingAtlas = buildingAtlas;
        pendingShows = shows;
        pendingLat = lat;
        pendingPaced = paced;
        pendingMotion = motion;
        // (one waiting whose place this takes was after them too)
        pendingAfterQuiet = pendingAfterQuiet || quietSince;
        quietSince = false;
        pendingGlyphs.addAll(placed);
        placed.clear();
        String ref = f.frameName();
        if (ref != null) pendingRef = ref;
        pendingRetire.addAll(retiring);
        retiring.clear();
        return true;
    }

    /**
     * Glyphs put in the atlases with no frame after them (an atlas's pages given back as the app rests), handed over as
     * a frame's are, after what was handed over before ({@code placed}: taken, the list cleared): put in by the GL thread
     * with the next frame it takes, or alone (takeGlyphs). Whether they were taken: not made for the context now.
     */
    synchronized boolean glyphsOnly(List<G> placed) {
        if (appGen != contextGen) {
            f.dropped(new ArrayList<>(placed));
            placed.clear();
            return false;
        }
        pendingGlyphs.addAll(placed);
        placed.clear();
        notifyAll();
        return true;
    }

    /** (GL thread) The glyphs handed over with no frame waiting to take them, taken (none: empty). */
    synchronized ArrayList<G> takeGlyphs() {
        if (pendingSeq >= 0 || pendingGlyphs.isEmpty()) return new ArrayList<>();
        ArrayList<G> out = pendingGlyphs;
        pendingGlyphs = new ArrayList<>();
        return out;
    }

    /** Only a native view's picture changed: the frame kept drawn again, at {@code shows}; whether it is to be. */
    synchronized boolean redrawAsked(long shows, boolean paced) {
        // (the frame kept is of the GL context before: the app's own for this one comes)
        if (appGen != contextGen) return false;
        int lat = f.built();
        redrawOwed = true;
        redrawShows = shows;
        redrawPaced = paced;
        if (redrawLat >= 0) f.merged(redrawLat, lat);
        redrawLat = lat;
        made++;
        notifyAll();
        return true;
    }

    /** The app's thread told of GL context {@code gen} (contextMade's), what it kept of the one before let go. */
    synchronized void contextTold(long gen) {
        appGen = gen;
        notifyAll();
    }

    // ---- the GL thread ----

    /**
     * A GL context made anew, its atlases empty (GL thread): the frame waiting let go undrawn, the frame kept owed
     * nothing; the context's count, to tell the app's thread (contextTold) once it let go of what it kept of the old.
     */
    synchronized long contextMade() {
        atlasRetry = retrySpent = degraded = false;
        if (pendingSeq >= 0) {
            f.dropPending();
            f.dropped(pendingGlyphs);
            pendingGlyphs = new ArrayList<>();
            pendingSeq = -1;
            pendingRef = null;
            // (its latency run's events the next frame's: pendingLat kept; what it was to let go, the next's)
        } else if (!pendingGlyphs.isEmpty()) {
            // (glyphs handed over alone, an atlas's pages among them: of the atlas gone)
            f.dropped(pendingGlyphs);
            pendingGlyphs = new ArrayList<>();
        }
        pendingPaced = false;
        pendingMotion = null;
        pendingAfterQuiet = quietSince = pendingReplaced = false;
        redrawOwed = false;
        redrawPaced = false;
        pending3dFrames = 0;
        backlogWakePending = false;
        return ++contextGen;
    }

    /** Wakes any GL thread blocked in {@link #awaitFresh} immediately so pause/surface teardown never stalls. */
    synchronized void cancelWait() {
        waitCancelled = true;
        notifyAll();
    }

    /** Re-enables {@link #awaitFresh} once the surface/view is active again. */
    synchronized void resumeWait() {
        waitCancelled = false;
    }

    /**
     * Waits up to {@code ms} for a frame of the app's for the context now, unless one is already there to draw (a new
     * surface's first, one at a new size: drawn rather than the frame kept). The app's thread may need something of the
     * GL thread to make it (a shader made, a layer read back: glSync) and wait for that: {@code asked} does it, run
     * here with the lock let go, or the two would wait for each other till the time is up.
     */
    void awaitFresh(int ms, Runnable asked) {
        final long from, until = System.nanoTime() + ms * 1_000_000L;
        synchronized (this) {
            if (ms <= 0 || waitCancelled || pendingSeq >= 0 || redrawOwed) return;
            from = made;
        }
        while (askedInstead(from, until)) asked.run();
    }

    /** Whether the GL thread was asked for something before the frame waited for came; false: the wait is over. */
    private synchronized boolean askedInstead(long from, long until) {
        while (!waitCancelled && pendingSeq < 0 && made == from) {
            long left = (until - System.nanoTime()) / 1_000_000L;
            if (left <= 0) break;
            if (glAsked) {
                glAsked = false;
                return true;
            }
            try {
                wait(left);
            } catch (InterruptedException e) {
                break;
            }
        }
        return false;
    }

    /** (the app's thread) It asked something of the GL thread and waits for that now: done before its next frame. */
    synchronized void glAsked() {
        glAsked = true;
        notifyAll();
    }

    /**
     * Checks whether the 3D frame backlog reached {@link #MAX_PENDING_3D_FRAMES} and arms
     * {@code backlogWakePending} atomically under {@code this} lock so GL {@link #take()} cannot
     * drain between the check and the arm (zero lost wakeups). Never blocks the logic thread.
     */
    synchronized boolean pauseIf3dBacklogFull() {
        if (pending3dFrames >= MAX_PENDING_3D_FRAMES) {
            backlogWakePending = true;
            return true;
        }
        backlogWakePending = false;
        return false;
    }

    /** Clears 3D backlog after a full drain (e.g. glSync) and reports whether logic should wake. */
    synchronized boolean clear3dBacklog() {
        pending3dFrames = 0;
        boolean wake = backlogWakePending;
        backlogWakePending = false;
        return wake;
    }

    synchronized int pending3dFrames() {
        return pending3dFrames;
    }

    /** The frame to draw (GL thread): the one pending taken, else the frame kept, and what is let go once it is drawn. */
    synchronized Taken<G> take() {
        Taken<G> t = new Taken<>();
        t.took = pendingSeq >= 0 && f.take(true);
        if (t.took) {
            t.atlasVersion = pendingAtlas;
            t.seq = pendingSeq;
            pendingSeq = -1;
            t.glyphs = pendingGlyphs;
            pendingGlyphs = new ArrayList<>();
            t.shows = pendingShows;
            t.ref = pendingRef != null ? pendingRef : redrawRef;
            pendingRef = null;
            t.lat = pendingLat;
            pendingLat = -1;
            t.paced = pendingPaced;
            pendingPaced = false;
            t.motion = pendingMotion;
            pendingMotion = null;
            t.afterQuiet = pendingAfterQuiet;
            pendingAfterQuiet = false;
            t.replaced = pendingReplaced;
            pendingReplaced = false;
            redrawPaced = false;
            pending3dFrames = 0;
            if (backlogWakePending) {
                backlogWakePending = false;
                t.wakeForBacklog = true;
            }
        }
        t.redraw = redrawOwed;
        redrawOwed = false;
        if (!t.took && t.redraw) {
            t.shows = redrawShows;
            t.ref = redrawRef;
            t.lat = redrawLat;
            t.paced = redrawPaced;
            redrawPaced = false;
        } else {
            if (!t.took) t.paced = false;
            redrawPaced = false;
            if (redrawLat >= 0) {
                f.merged(redrawLat, t.lat);
            }
        }
        redrawRef = null;
        redrawLat = -1;
        // (the frame taken shown: what the ones before it used is no longer on the screen once it is drawn; the frame
        // kept, drawn again, still draws what was asked to go with a frame not drawn yet)
        t.retire.addAll(owedRetire);
        owedRetire.clear();
        if (t.took) {
            t.retire.addAll(pendingRetire);
            pendingRetire.clear();
        }
        return t;
    }

    /**
     * The frame pending taken to read back (GL thread, the app's thread waiting: glSync), drawn on the screen as the next
     * frame (owed a drawing), what it lets go owed that one.
     */
    synchronized Taken<G> takeForSync() {
        Taken<G> t = new Taken<>();
        t.glyphs = pendingGlyphs;
        pendingGlyphs = new ArrayList<>();
        t.took = pendingSeq >= 0 && f.take(false);
        if (!t.took) return t;
        t.atlasVersion = pendingAtlas;
        t.seq = pendingSeq;
        pendingSeq = -1;
        t.lat = pendingLat;
        pendingLat = -1;
        redrawOwed = true;
        redrawShows = pendingShows;
        redrawPaced = pendingPaced;
        pendingPaced = false;
        // (drawn again as the frame kept: no swap of its own to follow on the screen; the frames let go before it, the
        // next taken's to be after)
        pendingMotion = null;
        quietSince = quietSince || pendingAfterQuiet;
        pendingAfterQuiet = false;
        pendingReplaced = false;
        if (pendingRef != null) redrawRef = pendingRef;
        pendingRef = null;
        owedRetire.addAll(pendingRetire);
        pendingRetire.clear();
        return t;
    }

    /**
     * Prepares a non-window {@code glSync} (anything other than {@code gles_drawn_pixels}, kind 1) without consuming
     * the pending window frame: {@code pendingSeq}, {@code pendingMotion}, {@code pendingShows}, {@code pendingPaced},
     * {@code pendingRetire}, and {@code redrawOwed} stay intact for the next {@link #take()} on {@code onDrawFrame}.
     * Any queued glyphs (including those handed over via {@link #glyphsOnly}) are still moved out once in order so
     * offscreen rendering sees up-to-date atlas pages.
     */
    synchronized Taken<G> takeForNonWindowSync() {
        Taken<G> t = new Taken<>();
        t.nonWindowSync = true;
        t.glyphs = pendingGlyphs;
        pendingGlyphs = new ArrayList<>();
        return t;
    }

    /** App thread. Invalidate glyph placements for the exact version this frame will carry. */
    boolean beginFrame() {
        int previous = buildingAtlas;
        buildingAtlas = atlasVersion;
        return buildingAtlas != previous;
    }

    boolean needsAtlasFrame() {
        return atlasRetry;
    }

    boolean allowPartialAtlas(boolean lowered) {
        return retrySpent && !lowered;
    }

    // A smaller square or a lower page cap makes even a repair already in flight stale. Each limit
    // can only fall finitely often. With no further progress, show what fits and stop asking.
    private boolean atlasLost(boolean lowered, Runnable retry) {
        if (allowPartialAtlas(lowered)) {
            degraded = true;
            return false;
        }
        atlasVersion++;
        degraded = false;
        atlasRetry = retrySpent = true;
        retry.run();
        return true;
    }

    private void accepted() {
        atlasRetry = false;
        retrySpent = degraded;
        degraded = false;
    }

    /** Only a fresh window frame can complete a repair. A clean synchronous job can run in the meantime. */
    boolean uploaded(Taken<G> t, boolean lost, boolean lowered, Runnable retry) {
        boolean stale = t.took && t.atlasVersion != atlasVersion;
        if (lost && (lowered || !stale) && atlasLost(lowered, retry)) return true;
        if (t.nonWindowSync) return false;
        if (stale) return true;
        if (t.took) accepted();
        return atlasRetry;
    }

    /** One-thread mode can flush several times. A rejected layer invalidates the rest of this frame. */
    boolean uploadedInline(boolean lost, boolean lowered, boolean presenting, Runnable retry) {
        if (lost && (lowered || buildingAtlas == atlasVersion)) atlasLost(lowered, retry);
        if (buildingAtlas != atlasVersion) return true;
        if (presenting) accepted();
        return false;
    }

    /** The old frame is still being drawn. Its pictures must live until a replacement is accepted. */
    synchronized void keepPictures(Taken<G> t) {
        pendingRetire.addAll(0, t.retire);
        t.retire.clear();
    }

    /**
     * How many frames handed over were never drawn, each's place taken by a newer one as it waited (the GL thread slower
     * than the app's thread makes them), since this was last read: read and put back to none at once (MBView, as the GL
     * thread draws).
     */
    synchronized int takeDropped() {
        int n = dropped;
        dropped = 0;
        return n;
    }

    /** The number of the frame pending, or past every task where there is none: the tasks before it may run now. */
    synchronized long pendingSeqNow() {
        return pendingSeq >= 0 ? pendingSeq : Long.MAX_VALUE;
    }

    /** The tasks numbered before {@code upto} done, in their order (GL thread); each one's failure said, not thrown. */
    void runTasks(long upto) {
        while (true) {
            Task t;
            synchronized (this) {
                t = tasks.peek();
                if (t == null || t.seq >= upto) return;
                tasks.poll();
            }
            run(t.r);
        }
    }

    /**
     * What a read back needs done first (GL thread, {@code t} takeForSync's): the tasks before the frame taken, and of
     * those after it the textures alone (the app may read back one it just asked for). A later stream's frame is not
     * latched: the frame taken is read, and drawn again, with what it was made with.
     */
    void runForRead(Taken<G> t) {
        if (t.took) runTasks(t.seq);
        ArrayList<Runnable> textures = new ArrayList<>();
        synchronized (this) {
            tasks.removeIf(k -> {
                if (k.texture) textures.add(k.r);
                return k.texture;
            });
        }
        runAll(textures);
    }

    /** {@code rs} done in their order (GL thread); each one's failure said, not thrown. */
    void runAll(List<Runnable> rs) {
        for (Runnable r : rs) run(r);
    }

    private void run(Runnable r) {
        try {
            r.run();
        } catch (RuntimeException e) {
            f.failed(e);
        }
    }

    // ---- read by its test ----

    synchronized long made() {
        return made;
    }

    synchronized long quiet() {
        return quiet;
    }

    synchronized boolean pending() {
        return pendingSeq >= 0;
    }

    synchronized boolean redrawOwed() {
        return redrawOwed;
    }
}
