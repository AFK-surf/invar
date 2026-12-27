package dev.invar;

/**
 * What the screen did with the frames the GL thread swapped (GL thread only, no lock): each app frame drawn is kept
 * here by the id of the swap that presents it (EGL_ANDROID_get_frame_timestamps' next frame id, Native.latencyFrame)
 * until the system says when its GPU work completed and when the display showed it (Native.latencyTimes), then
 * settled once, oldest first: a frame the display never showed (-1), shown past what it owed, or shown with refreshes
 * gone stale since the frame before in a motion going on, is jank, counted with the refreshes it missed; how long its
 * GPU work took from the GL thread's start is counted apart. Its state alone, no Android: android/pacer/
 * PresentTrackerTest.java runs it on a plain JVM (scripts/check-android-host.sh, step 1).
 *
 * <p>The refreshes a frame missed (mirrors packages/ui present_ledger.pion's ShowBook: each refresh settled once):
 * <ul>
 *   <li>Chained to the frame shown before it (the same continuity, that one asking for the next vsync or this one
 *   drawn at the vsync after that one's: a motion going on): the refreshes between the two that showed nothing new,
 *   {@code round(gap / period) - 1} where the gap passed 1.5 periods (under 2 s: longer is a rest). A pipeline whose every frame lands a refresh past
 *   its expected time while the screen changes every refresh misses none: its lateness is latency, never jank.
 *   <li>Unchained (the first frame of a motion, after a rest or a frame never shown): how far past its expected
 *   presentation time ({@code shows}) it landed, {@code round(late / period)} where it passed half a period.
 * </ul>
 * Never chained: a frame after frames let go as showing nothing new (FrameMail's quiet frames, no swap for them): the
 * screen stood still on purpose, as a rest, so the refreshes between it and the frame shown before are none it missed
 * (a spinner stepping every 100 ms is not 11 refreshes late each step); it owes what its own {@code shows} says.
 * Never jank: a frame paced on purpose (made under the 20 Hz low-rate vote: its slowness asked for; the first made as
 * the vote ends, a display still ramping up from it, is counted as any), one whose times never came
 * (still pending after 500 ms, its id no longer kept, more than 16 in flight: retired silently, the chain broken so
 * the next is not blamed for it), a device that never says when a frame was shown (-1 before any frame shown since
 * the surface began counts nothing), and anything across a reset (pause, a surface gone or made).
 *
 * <p>Each active frame counted as jank is given one cause, the first of these that holds (the causes sum to the active
 * jank; none changes what is counted). {@code due} is when it had to show: its own {@code shows}, or, linked to the
 * frame shown before (chained, the host having drawn none between), a period after that one where that is later. Its
 * limit is its timeline's deadline moved on by as many periods as {@code due} is past {@code shows}: a pipeline a
 * refresh behind throughout passes every deadline and misses nothing. On time is up to half a period past.
 * <ol>
 *   <li>{@link #NEVER_SHOWN}: the display never showed it.
 *   <li>{@link #HOST_DRAWN}: chained, frames the host drew alone between (never submitted here: the screen was moving),
 *   and it on time by its own {@code shows}, or none said: the count's gap is no miss. Late by its own {@code shows},
 *   judged below as unlinked.
 *   <li>{@link #RATE_CHANGE}: linked, its period over 1/16 off the frame before's, the gap within 1.5 of the longer.
 *   <li>Unlinked, shown the refresh right after a frame shown so late that it held the one this was due at: that
 *   frame's cause ({@link #UNKNOWN} where it had none).
 *   <li>On time, so what was due was itself refreshes on. By the vsyncs the two were drawn for: under 1.5 periods apart,
 *   the system moved its time ({@link #SYSTEM_LATE}); further, and not following the app's frame before,
 *   {@link #SKIPPED_BEAT} (UNKNOWN where the display's mode is slower than the period said and the vsyncs one of its
 *   refreshes apart); following it, but one between replaced as it waited for this thread, this thread's: CPU_LATE or
 *   DRAW_BLOCKED by the frame before, its swap with it (what held the thread), against the limit of the first refresh
 *   missed; else UNKNOWN.
 *   <li>Late, drawn after its limit: {@link #DRAW_BLOCKED} where it would have ended by it without the time its thread
 *   did not run, else {@link #CPU_LATE}: begun after it, or the thread's CPU time not known, too.
 *   <li>Late, drawn by its limit: {@link #GPU_LATE} or {@link #SYSTEM_LATE} by whether its GPU work completed after the
 *   limit, UNKNOWN where that time is not said.
 * </ol>
 * With no {@code shows} (before Android 13, the keyboard's frames) {@code due} is the frame before's showing and as many
 * periods as their vsyncs are apart; with no deadline only a frame still being drawn at {@code due} itself is known to be
 * late by this thread, CPU_LATE unless the time it did not run would account for it (UNKNOWN). DRAW_BLOCKED is every wait
 * of the thread together (a free buffer, a lock, a CPU to run on): nothing here tells them apart. The end of drawing is
 * read right before eglSwapBuffers, a little before the frame is really handed over.
 */
final class PresentTracker {
    /** When the system says a frame's GPU work completed and when the display showed it (Native.latencyTimes). */
    interface Times {
        /**
         * Fills {@code out} with frame {@code id}'s rendering complete, composition latch, first composition start
         * and display present (ns, CLOCK_MONOTONIC; -1 never, or not said by this device at all; -2 not yet): 1, else 0
         * (its id no longer kept, no EGL).
         */
        int read(long id, long[] out);
    }

    static final int SLOTS = 16;
    /** EGL_TIMESTAMP_PENDING_ANDROID, EGL_TIMESTAMP_INVALID_ANDROID. */
    static final long PENDING = -2L, INVALID = -1L;
    /** A frame still pending this long after its swap is let go uncounted. */
    static final long RETIRE_NS = 500_000_000L;
    static final long GPU_OVER_8_NS = 8_333_333L, GPU_OVER_16_NS = 16_666_667L;
    static final long GPU_MOST_NS = 60_000_000_000L;
    /** Gaps this long or longer are a rest, not a motion's stale refreshes. */
    static final long GAP_MOST_NS = 2_000_000_000L;
    /**
     * The fields of {@link #take}: counts, then the worst GPU time and miss (ms), then the display's top rate (Hz), then
     * the rate diagnostics (active frames by measured period, its fewest and most ms, and those off the display's mode),
     * then the active jank by cause ({@link #CAUSES} from {@link #CAUSE_AT}, in the causes' order: their sum is field 4).
     */
    static final int FIELDS = 33;
    static final int CAUSE_AT = 24, CAUSES = 9;
    /** Why an active frame was jank (above). The order hosts and @hostapi.JankCauses share: only ever appended to. */
    static final int NEVER_SHOWN = 0, RATE_CHANGE = 1, CPU_LATE = 2, GPU_LATE = 3, SKIPPED_BEAT = 4, SYSTEM_LATE = 5,
            UNKNOWN = 6, HOST_DRAWN = 7, DRAW_BLOCKED = 8;
    /** ({@link #handed}: drawn by its limit) */
    private static final int IN_TIME = -1;
    static final long HZ_60_PERIOD_NS = (long) (1e9 / 65.0); // ThermalState.LOW
    /** Active frames' measured period buckets: 82..96 Hz (a true 90 Hz; 96 Hz is 1.25e9 / 120's bound), 65..82 Hz. */
    static final long HZ_90_PERIOD_NS = (long) (1e9 / 96.0);
    static final long HZ_80_PERIOD_NS = (long) (1e9 / 82.0);
    /** A frame's measured rate this far off the display's mode (a fraction of it) counts as off its mode. */
    static final double MODE_MISMATCH = 0.10;

    // the frames in flight, a ring oldest first (head, count)
    private final long[] id = new long[SLOTS];
    private final long[] drawStart = new long[SLOTS];
    private final long[] drawEnd = new long[SLOTS];
    private final long[] cpuDelta = new long[SLOTS];
    private final long[] shows = new long[SLOTS];
    private final long[] period = new long[SLOTS];
    private final float[] topRate = new float[SLOTS];
    private final float[] modeHz = new float[SLOTS];
    private final long[] gen = new long[SLOTS];
    private final long[] submitted = new long[SLOTS];
    private final boolean[] paced = new boolean[SLOTS];
    private final boolean[] gpuPaced = new boolean[SLOTS];
    private final boolean[] active = new boolean[SLOTS];
    private final boolean[] voteTop = new boolean[SLOTS];
    private final boolean[] settling = new boolean[SLOTS];
    private final boolean[] askedNext = new boolean[SLOTS];
    private final boolean[] following = new boolean[SLOTS];
    private final boolean[] afterQuiet = new boolean[SLOTS];
    private final boolean[] timed = new boolean[SLOTS];
    private final long[] deadline = new long[SLOTS];
    private final long[] vsync = new long[SLOTS];
    private final boolean[] replaced = new boolean[SLOTS];
    private final boolean[] hostDrew = new boolean[SLOTS];
    private final long[] heldEnd = new long[SLOTS];
    private final long[] heldCpu = new long[SLOTS];
    private int head, count;
    private final long[] t = new long[4];

    // the frame shown last (0: none, or the chain broken), its continuity, whether it asked for the next vsync; whether
    // the display has said it showed any frame since the surface began counting
    private long prevPresentNs;
    private long prevGen;
    private boolean prevAskedNext;
    private boolean sawPresent;
    // only for the causes: the rest of that frame (read only where chained to it); then the last frame shown at all, the
    // chain broken or not, and what made it late (UNKNOWN: nothing known to); whether the host drew since the last submit
    private long prevPeriod, prevVsync, prevDrawStart, prevHeldEnd, prevHeldCpu;
    private long lastPresentNs;
    private int lastCause = UNKNOWN;
    private boolean hostPending;

    // what settled since take last read
    private int presentFrames, presentJank, presentMissedBeats, activeFrames, activeJank, activeLowHz;
    private int trueGpuFrames, trueGpuOver8, trueGpuOver16;
    private double trueGpuWorstMs, worstMissMs, topHz;
    private double trueGpuMs, timedTrueGpuMs;
    private int timedTrueGpuFrames;
    private int activeHz60, activeVoteTop, activeSettling, settlingRedraws;
    private int activeHz90, activeHzMid, activeModeMismatch;
    private double activePeriodMinMs, activePeriodMaxMs;
    private final int[] causes = new int[CAUSES];
    private boolean changed;

    /**
     * App frame {@code frameId} swapped (GL thread, right before its swap; a negative id, the extension missing, keeps
     * nothing): its GL thread work from {@code drawStartNs} to {@code drawEndNs} with {@code cpuDeltaNs} of the
     * thread's CPU in it (-1 not known), the time it is to be shown ({@code showsNs}, 0 none said), the display's
     * frame and top rate as it was made, its continuity, whether it was paced on purpose ({@code isPaced}: made under
     * the low-rate vote itself, never jank), whether its swap may sleep for a slow display ({@code isGpuPaced}: the
     * vote, its exit, or a display still ramping up from it; its GPU time then left the sleep out), part of an
     * interaction ({@code active}), whether it asked for the next vsync ({@code askedNext}) and was drawn at the vsync
     * after the frame before's ({@code following}).
     */
    void submit(long frameId, long drawStartNs, long drawEndNs, long cpuDeltaNs, long showsNs, long framePeriodNs,
                float top, long continuityGen, boolean isPaced, boolean isGpuPaced, boolean isActive,
                boolean isAskedNext, boolean isFollowing, long submittedNs) {
        submit(frameId, drawStartNs, drawEndNs, cpuDeltaNs, showsNs, framePeriodNs, top, continuityGen, isPaced,
                isGpuPaced, isActive, isAskedNext, isFollowing, false, submittedNs);
    }

    /**
     * As {@link #submit(long, long, long, long, long, long, float, long, boolean, boolean, boolean, boolean, boolean,
     * long)}, after frames let go as showing nothing new ({@code isAfterQuiet}: never chained to the frame shown before).
     */
    void submit(long frameId, long drawStartNs, long drawEndNs, long cpuDeltaNs, long showsNs, long framePeriodNs,
                float top, long continuityGen, boolean isPaced, boolean isGpuPaced, boolean isActive,
                boolean isAskedNext, boolean isFollowing, boolean isAfterQuiet, long submittedNs) {
        submit(frameId, drawStartNs, drawEndNs, cpuDeltaNs, showsNs, framePeriodNs, top, continuityGen, isPaced,
                isGpuPaced, isActive, isAskedNext, isFollowing, isAfterQuiet, submittedNs, false, false);
    }

    void submit(long frameId, long drawStartNs, long drawEndNs, long cpuDeltaNs, long showsNs, long framePeriodNs,
                float top, long continuityGen, boolean isPaced, boolean isGpuPaced, boolean isActive,
                boolean isAskedNext, boolean isFollowing, boolean isAfterQuiet, long submittedNs,
                boolean votedTop, boolean wasSettling) {
        submit(frameId, drawStartNs, drawEndNs, cpuDeltaNs, showsNs, framePeriodNs, top, continuityGen, isPaced,
                isGpuPaced, isActive, isAskedNext, isFollowing, isAfterQuiet, submittedNs, votedTop, wasSettling, 0f);
    }

    /**
     * As the one before, with the rate of the display's mode as the frame was made ({@code displayModeHz},
     * Display.getRefreshRate(); 0 not known): an active frame's measured period this far off it counts as off its mode.
     */
    void submit(long frameId, long drawStartNs, long drawEndNs, long cpuDeltaNs, long showsNs, long framePeriodNs,
                float top, long continuityGen, boolean isPaced, boolean isGpuPaced, boolean isActive,
                boolean isAskedNext, boolean isFollowing, boolean isAfterQuiet, long submittedNs,
                boolean votedTop, boolean wasSettling, float displayModeHz) {
        submit(frameId, drawStartNs, drawEndNs, cpuDeltaNs, showsNs, framePeriodNs, top, continuityGen, isPaced,
                isGpuPaced, isActive, isAskedNext, isFollowing, isAfterQuiet, submittedNs, votedTop, wasSettling,
                displayModeHz, 0L, 0L, false);
    }

    /**
     * As the one before, with what only the causes read: the deadline of the timeline {@code showsNs} is of and the
     * vsync it was drawn for (0 not said), and whether it took the place of a frame never drawn ({@code isReplaced}).
     */
    void submit(long frameId, long drawStartNs, long drawEndNs, long cpuDeltaNs, long showsNs, long framePeriodNs,
                float top, long continuityGen, boolean isPaced, boolean isGpuPaced, boolean isActive,
                boolean isAskedNext, boolean isFollowing, boolean isAfterQuiet, long submittedNs,
                boolean votedTop, boolean wasSettling, float displayModeHz, long deadlineNs, long vsyncNs,
                boolean isReplaced) {
        if (frameId < 0) return;
        int i;
        boolean again = false;
        if (count > 0 && id[slot(count - 1)] == frameId) {
            // (no swap since the last kept: the same frame drawn again, the newest said of it)
            i = slot(count - 1);
            again = true;
        } else {
            if (count == SLOTS) {
                // (its times never read: let go uncounted, the next not blamed for it)
                head = (head + 1) % SLOTS;
                count--;
                prevPresentNs = 0L;
            }
            i = slot(count);
            count++;
        }
        id[i] = frameId;
        if (!again) timed[i] = false;
        drawStart[i] = drawStartNs;
        drawEnd[i] = drawEndNs;
        cpuDelta[i] = cpuDeltaNs;
        shows[i] = showsNs;
        period[i] = framePeriodNs;
        topRate[i] = top;
        modeHz[i] = displayModeHz;
        gen[i] = continuityGen;
        paced[i] = isPaced;
        gpuPaced[i] = isGpuPaced;
        active[i] = isActive;
        voteTop[i] = votedTop;
        settling[i] = wasSettling;
        askedNext[i] = isAskedNext;
        following[i] = isFollowing;
        // (the same frame said again keeps that frames were let go before it)
        afterQuiet[i] = isAfterQuiet || (again && afterQuiet[i]);
        submitted[i] = submittedNs;
        deadline[i] = deadlineNs;
        vsync[i] = vsyncNs;
        replaced[i] = isReplaced || (again && replaced[i]);
        hostDrew[i] = hostPending || (again && hostDrew[i]);
        hostPending = false;
        heldEnd[i] = drawEndNs;
        heldCpu[i] = cpuDeltaNs;
    }

    /**
     * What the system says of the frames in flight now (GL thread, its EGL surface current; never blocks): those whose
     * display present is said settled, oldest first, up to the first still pending. A display that never says it leaves
     * a frame's GPU work to wait for. Whether anything settled counts.
     */
    boolean poll(Times times, long nowNs) {
        while (count > 0) {
            int i = head;
            if (times.read(id[i], t) == 0) {
                retire(true);
                continue;
            }
            long present = t[3];
            boolean waits = present == PENDING || (present == INVALID && !sawPresent && t[0] == PENDING);
            if (waits && nowNs - submitted[i] <= RETIRE_NS) break;
            gpu(i, t[0]);
            if (present == PENDING) {
                retire(true);
                continue;
            }
            settle(i, present, t[0]);
            retire(false);
        }
        return changed;
    }

    /** Whether frames are in flight, their times not said yet. */
    int inFlight() {
        return count;
    }

    /**
     * A continuity broken (a pause, the surface gone or made anew): the frames in flight let go uncounted, nothing
     * after chained to what came before.
     */
    void reset() {
        head = 0;
        count = 0;
        prevPresentNs = 0L;
        prevAskedNext = false;
        sawPresent = false;
        lastPresentNs = 0L;
        lastCause = UNKNOWN;
        hostPending = false;
        // presentPoll takes present counts after each poll, but a redraw can arrive between polls.
        if (presentFrames == 0 && trueGpuFrames == 0) changed = false;
        activeHz60 = activeVoteTop = activeSettling = settlingRedraws = 0;
        activeHz90 = activeHzMid = activeModeMismatch = 0;
        activePeriodMinMs = activePeriodMaxMs = 0;
    }

    /** The host drew a frame alone (self-drive: the app's thread asleep, nothing submitted for it), before the next submit. */
    void noteHostFrame() {
        hostPending = true;
    }

    void noteSettlingRedraw() {
        settlingRedraws++;
        changed = true;
    }

    /**
     * The frame submitted last was timed by stage (gles_render.h's GPU stages, Native.gpuStagesTimedLast): its true GPU
     * time summed apart as well, a timed frame's against its neighbours'.
     */
    void timedLast(boolean isTimed) {
        if (count > 0) timed[slot(count - 1)] = isTimed;
    }

    /**
     * What settled since the last read into {@code out} ({@link #FIELDS} long): present frames, jank, missed beats,
     * active frames, active jank, active at a low rate, true GPU frames, over 8.3 ms, over 16.7 ms, the worst true GPU
     * time (ms), the worst miss (ms), the display's top rate (Hz, 0 not known), the true GPU time summed (ms), that of
     * the frames timed by stage summed (ms) and how many, active frames at 65 Hz or less, with a top vote,
     * or with glass settling, and settling-only redraws, then active frames measured at 82..96 Hz and at 65..82 Hz,
     * the fewest and most ms of an active frame's measured period (0 none), and active frames whose measured rate is
     * more than 10% off the display's mode said with it, then the active jank by cause. Returns true for a new delta and clears it.
     */
    boolean take(double[] out) {
        if (!changed) return false;
        out[0] = presentFrames;
        out[1] = presentJank;
        out[2] = presentMissedBeats;
        out[3] = activeFrames;
        out[4] = activeJank;
        out[5] = activeLowHz;
        out[6] = trueGpuFrames;
        out[7] = trueGpuOver8;
        out[8] = trueGpuOver16;
        out[9] = trueGpuWorstMs;
        out[10] = worstMissMs;
        out[11] = topHz;
        out[12] = trueGpuMs;
        out[13] = timedTrueGpuMs;
        out[14] = timedTrueGpuFrames;
        out[15] = activeHz60;
        out[16] = activeVoteTop;
        out[17] = activeSettling;
        out[18] = settlingRedraws;
        out[19] = activeHz90;
        out[20] = activeHzMid;
        out[21] = activePeriodMinMs;
        out[22] = activePeriodMaxMs;
        out[23] = activeModeMismatch;
        for (int k = 0; k < CAUSES; k++) {
            out[CAUSE_AT + k] = causes[k];
            causes[k] = 0;
        }
        activeHz60 = activeVoteTop = activeSettling = settlingRedraws = 0;
        activeHz90 = activeHzMid = activeModeMismatch = 0;
        activePeriodMinMs = activePeriodMaxMs = 0;
        presentFrames = presentJank = presentMissedBeats = activeFrames = activeJank = activeLowHz = 0;
        trueGpuFrames = trueGpuOver8 = trueGpuOver16 = 0;
        trueGpuWorstMs = worstMissMs = topHz = 0;
        trueGpuMs = timedTrueGpuMs = 0;
        timedTrueGpuFrames = 0;
        changed = false;
        return true;
    }

    /**
     * The swap of the frame submitted last returned at {@code doneNs}, {@code cpuNs} of the thread's CPU since its drawing
     * began (-1 not known): how long it held the thread, for a frame replaced as it waited behind it.
     */
    void swappedLast(long doneNs, long cpuNs) {
        if (count == 0) return;
        heldEnd[slot(count - 1)] = doneNs;
        heldCpu[slot(count - 1)] = cpuNs;
    }

    private int slot(int k) {
        return (head + k) % SLOTS;
    }

    private void retire(boolean silently) {
        head = (head + 1) % SLOTS;
        count--;
        if (silently) prevPresentNs = 0L;
    }

    /**
     * The GPU's time for frame {@code i}, from the GL thread's start to its rendering complete: paced, from where its
     * CPU work could have begun (the lazy dequeueBuffer's sleep for a slow vote left out), its GL work kept.
     */
    private void gpu(int i, long renderingComplete) {
        if (renderingComplete <= 0) return;
        long start = drawStart[i];
        if (gpuPaced[i] && cpuDelta[i] >= 0) start = Math.max(drawStart[i], drawEnd[i] - cpuDelta[i]);
        long ns = renderingComplete - start;
        if (ns < 0 || ns > GPU_MOST_NS) return;
        trueGpuFrames++;
        if (ns > GPU_OVER_8_NS) trueGpuOver8++;
        if (ns > GPU_OVER_16_NS) trueGpuOver16++;
        double ms = ns / 1e6;
        if (ms > trueGpuWorstMs) trueGpuWorstMs = ms;
        trueGpuMs += ms;
        if (timed[i]) {
            timedTrueGpuMs += ms;
            timedTrueGpuFrames++;
        }
        topRate(i);
        changed = true;
    }

    /** The display's top rate as frame {@code i} was made, said with what it counted (never alone). */
    private void topRate(int i) {
        if (topRate[i] > 0) topHz = topRate[i];
    }

    /** Who kept the frame drawn from {@code start} to {@code end}, {@code cpu} of it running (-1 not known), past {@code limit}. */
    private static int handed(long start, long end, long cpu, long limit) {
        if (end <= limit) return IN_TIME;
        // (without the time it did not run, it would have ended at start + cpu)
        return cpu >= 0 && start + cpu <= limit ? DRAW_BLOCKED : CPU_LATE;
    }

    /** Why frame {@code i}, jank, was shown when it was (the class's list, in its order). */
    private int cause(int i, long present, long renderingComplete, boolean chained) {
        long p = period[i], s = shows[i];
        boolean hosted = chained && hostDrew[i], linked = chained && !hosted;
        boolean onTime = s > 0 && present <= s + p / 2;
        if (hosted && (s <= 0 || onTime)) return HOST_DRAWN;
        if (linked && Math.abs(p - prevPeriod) * 16 > prevPeriod
                && present - prevPresentNs <= Math.max(p, prevPeriod) * 3L / 2L) {
            return RATE_CHANGE;
        }
        if (!chained && lastPresentNs > 0 && present - lastPresentNs <= p * 3L / 2L && lastPresentNs + p > s + p / 2) {
            return lastCause;
        }
        // (from here linked, or its own shows said)
        long apart = linked && vsync[i] > 0 && prevVsync > 0 ? vsync[i] - prevVsync : -1L;
        long due;
        if (s > 0) {
            due = linked ? Math.max(s, prevPresentNs + p) : s;
        } else {
            if (apart < 0) return UNKNOWN;
            due = prevPresentNs + Math.max(1L, Math.round((double) apart / p)) * p;
            onTime = present <= due + p / 2;
        }
        if (onTime) {
            if (apart < 0) return UNKNOWN;
            if (apart < p * 3L / 2L) return SYSTEM_LATE;
            if (!following[i]) {
                float mode = modeHz[i];
                boolean slowMode = mode > 0f && 1e9 / p - mode > MODE_MISMATCH * mode && apart <= 1.5e9 / mode;
                return slowMode ? UNKNOWN : SKIPPED_BEAT;
            }
            if (!replaced[i]) return UNKNOWN;
            if (s <= 0 || deadline[i] <= 0) return CPU_LATE;
            // (the frame replaced was due the refresh after the one before; that one held the thread)
            int held = handed(prevDrawStart, prevHeldEnd, prevHeldCpu, limit(i, prevPresentNs + p));
            return held == DRAW_BLOCKED ? DRAW_BLOCKED : CPU_LATE;
        }
        if (s <= 0 || deadline[i] <= 0) {
            return handed(drawStart[i], drawEnd[i], cpuDelta[i], due) == CPU_LATE ? CPU_LATE : UNKNOWN;
        }
        long limit = limit(i, due);
        int thread = handed(drawStart[i], drawEnd[i], cpuDelta[i], limit);
        if (thread != IN_TIME) return thread;
        if (renderingComplete <= 0 || renderingComplete < drawStart[i]) return UNKNOWN;
        return renderingComplete > limit ? GPU_LATE : SYSTEM_LATE;
    }

    /** By when frame {@code i} had to be ready to show at {@code due}: its deadline, as many periods on (or back). */
    private long limit(int i, long due) {
        return deadline[i] + Math.round((double) (due - shows[i]) / period[i]) * period[i];
    }

    private void settle(int i, long present, long renderingComplete) {
        if (present > 0) sawPresent = true;
        if (paced[i]) {
            // (slow on purpose: nothing it does is jank, and nothing after is chained to it)
            prevPresentNs = 0L;
            if (present > 0) {
                lastPresentNs = present;
                lastCause = UNKNOWN;
            }
            return;
        }
        if (present <= 0) {
            // never shown (-1), counted only where this display says when it shows frames at all
            prevPresentNs = 0L;
            if (present != INVALID || !sawPresent) return;
            presentFrames++;
            presentJank++;
            presentMissedBeats++;
            if (active[i]) {
                activeFrames++;
                activeJank++;
                causes[NEVER_SHOWN]++;
            }
            topRate(i);
            changed = true;
            return;
        }
        long p = period[i];
        presentFrames++;
        if (active[i]) {
            activeFrames++;
            if (topRate[i] > 0 && p > (long) (1.25e9 / topRate[i])) activeLowHz++;
            if (p >= HZ_60_PERIOD_NS) activeHz60++;
            if (p > 0) {
                if (p >= HZ_90_PERIOD_NS && p < HZ_80_PERIOD_NS) activeHz90++;
                else if (p >= HZ_80_PERIOD_NS && p < HZ_60_PERIOD_NS) activeHzMid++;
                double ms = p / 1e6;
                if (activePeriodMinMs <= 0 || ms < activePeriodMinMs) activePeriodMinMs = ms;
                if (ms > activePeriodMaxMs) activePeriodMaxMs = ms;
                float mode = modeHz[i];
                if (mode > 0f && Math.abs(1e9 / p - mode) > MODE_MISMATCH * mode) activeModeMismatch++;
            }
            if (voteTop[i]) activeVoteTop++;
            if (settling[i]) activeSettling++;
        }
        long missed = 0;
        double missMs = 0;
        // (a gap of 2 s or more is a rest: the frame after it owes what its own shows says, as a motion's first)
        boolean chained = !afterQuiet[i] && prevPresentNs > 0 && gen[i] == prevGen && p > 0
                && (prevAskedNext || following[i]) && present - prevPresentNs < GAP_MOST_NS;
        if (chained) {
            long gap = present - prevPresentNs;
            if (gap > p * 3L / 2L) {
                missed = Math.max(1L, Math.round((double) gap / p) - 1L);
                missMs = (gap - p) / 1e6;
            }
        } else if (shows[i] > 0 && p > 0 && present > shows[i] + p / 2) {
            missed = Math.max(1L, Math.round((double) (present - shows[i]) / p));
            missMs = (present - shows[i]) / 1e6;
        }
        if (missed > 0) {
            presentJank++;
            presentMissedBeats += (int) Math.min(missed, Integer.MAX_VALUE);
            if (missMs > worstMissMs) worstMissMs = missMs;
            lastCause = cause(i, present, renderingComplete, chained);
            if (active[i]) {
                activeJank++;
                causes[lastCause]++;
            }
        } else if (shows[i] <= 0 || present <= shows[i] + p / 2) {
            // (else late still, by what made the frames before it late: their cause kept)
            lastCause = UNKNOWN;
        }
        lastPresentNs = present;
        prevPeriod = p;
        prevVsync = vsync[i];
        prevDrawStart = drawStart[i];
        prevHeldEnd = heldEnd[i];
        prevHeldCpu = heldCpu[i];
        prevPresentNs = present;
        prevGen = gen[i];
        prevAskedNext = askedNext[i];
        topRate(i);
        changed = true;
    }
}
