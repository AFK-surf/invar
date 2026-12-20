package dev.invar;

/**
 * The rate this surface's frames want of the display (Surface.setFrameRate), said as the system's own views say
 * theirs (a list flung, a view moved: Android 15's frame rate categories): the display's highest while the app
 * draws frame after frame (a motion, the hand moving what it holds), and from a finger going down (as the system's
 * touch boost: the motion it starts is not where the display goes over to it) until it lifts; nothing once a vsync
 * passes with none drawn and no finger on the screen. Withdrawn as a single vsync passed with none drawn while a
 * finger was down, it went down and up again within a gesture, wherever a vsync brought no touch (a finger slowing,
 * the touches' own rate a little off the display's), and each change of the display's rate can step what moves (OPPO
 * Find N6, 0.1.5814: scrolling stepped all along, its frames 1.3–2.7 ms).
 * A surface that says nothing is left at the rate the system picks for it from how often its buffers came: a phone
 * that does 120 Hz (an OPPO Find N6) kept the display at 60 for the app, every motion with half the frames its
 * own views' get. Said only while it moves: a rate said keeps the display at it for as long as the surface shows,
 * still or not.
 *
 * <p>All mutable voting state is owned by the drawing thread, with a single volatile mirror
 * ({@link #pacedActive}) readable lock-free by the GL thread. Interacts with {@link FrameScheduler}
 * solely through the explicit {@link Probe} callbacks (including {@code consumeExternalForLastVsync}).
 */
final class RateVoter {
    /** Read-only probe into scheduler/view state needed by refresh-rate policy. */
    interface Probe {
        boolean hasAppWanted();

        boolean isTouching();

        float topRate();

        boolean consumeExternalForLastVsync();

        /**
         * Whether the field is being typed into now: open for it ({@link FramePacer.Platform#typing}) and a key struck
         * within {@link FramePacer#TYPING_BURST_NS} or the keyboard moving ({@link FramePacer#typingNow}).
         */
        boolean typing();
    }

    private final FramePacer.Platform p;
    private final Probe probe;

    /** The rate this surface says of the display now (drawing thread; 0 none: a new surface says nothing). */
    private float rateSaid;
    /**
     * Whether {@link #rateSaid} may no longer hold on the display (drawing thread): the surface moved to another display,
     * physical mode or rotation ({@link #displayChanged}) and saying it again has not yet gone through. While set, the
     * next rate said goes to the surface even if it equals {@link #rateSaid}.
     */
    private boolean rateStale;
    /** Whether the current rate vote is a low-rate paced vote (drawing thread). */
    private boolean pacedSaid;
    /** Whether the preceding drawn frame carried external demand (drawing thread). */
    private boolean prevExternal;
    /** Whether a low-rate paced vote was exited before the next frame handed over (drawing thread). */
    private boolean pacedExitPending;
    /** Whether a vsync callback is watching for the typing burst to lapse (drawing thread): typingChanged once it does. */
    private boolean typingWatched;
    /** Read-only mirror of {@link #pacedSaid} for the GL thread to check without a data race. */
    private volatile boolean pacedActive;
    /** Surface generation counter: invalidates stale stillFor countdowns across surface recreation (drawing thread). */
    private int surfaceGen;
    /** The app's frames drawn (drawing thread): one drawn since a frame that asked for none is told by it. */
    private int drawn;
    /** The last frame drawn that moved something (drawing thread): a motion, the hand moving what it holds. */
    private int moved;
    /** The motion whose end is being counted down to saying no rate (drawing thread; -1 none). */
    private int stillFrom = -1;
    /**
     * Whether that countdown ran out with a frame asked for (drawing thread): the frame says it, let go unless it moves
     * something (a paced step goes straight to its rate), the next vsync's callback letting go if it never comes.
     */
    private boolean stillDue;

    RateVoter(FramePacer.Platform p, Probe probe) {
        this.p = p;
        this.probe = probe;
    }

    private boolean nonPacedActive() {
        return p.glSettling() || p.pictureActive();
    }

    /** The rate the surface says of the display now (drawing thread; 0 none). */
    float rateSaid() {
        return rateSaid;
    }

    /** Whether the surface is currently holding a low-rate paced vote (readable from any thread). */
    boolean isPacedActive() {
        return pacedActive;
    }

    /** Applies the frame's display-rate vote and returns whether a low-rate paced vote is active. */
    boolean applyRate(boolean more, boolean later, boolean following, float paced, boolean externalDemand) {
        boolean ext = externalDemand || probe.consumeExternalForLastVsync();
        // On a slow display even a single background update can follow a spinner frame by one vsync.
        // Keep the paced vote (or release it when pacing ends) until two adjacent external frames
        // show sustained demand. Input, pending work and non-paced motion still lift immediately.
        boolean extBurst = ext && prevExternal && following;
        prevExternal = ext;
        boolean touching = probe.isTouching();
        float topRate = probe.topRate();
        drawn++;
        if (paced > 0 && !more && !later && !touching && !probe.typing() && !extBurst
                && !probe.hasAppWanted() && !nonPacedActive()) {
            if (!pacedSaid && rateSaid != 0 && !stillDue) {
                // The display's highest said for a motion, a finger or a settle is kept its full second (stillAfter)
                // rather than dropped to the paced rate on the next spinner step: a stream's spinner between bursts
                // otherwise went 120 <-> 20 Hz on every burst (15.5 setFrameRate/s, 28 display mode changes in 78 s).
                // A paced step moves nothing, so it does not keep the countdown going.
                stillAfter(moved);
            } else {
                // (a second run out: straight from the highest to the paced rate, no rate between; if that fails, the
                // run-out second's own callback lets go at the next vsync, `moved` and its countdown left as they were)
                boolean due = stillDue;
                stillDue = false;
                if (!due) moved = drawn;
                if (sayRate(paced)) {
                    if (due) {
                        stillFrom = -1;
                        moved = drawn;
                    }
                    pacedSaid = true;
                    pacedExitPending = false;
                    pacedActive = true;
                    // Dekker barrier recheck: if GL thread set nonPacedActive just as pacedActive became true, lift now.
                    if (nonPacedActive()) recheckRate();
                }
            }
        } else {
            int movedBefore = moved;
            boolean wasPaced = pacedSaid;
            if (wasPaced && paced == 0 && !more && !later && !touching && !probe.typing()
                    && !extBurst && !nonPacedActive() && !probe.hasAppWanted()) {
                // Pure paced animation ended naturally (even with following==true on 50ms LTPO): drop directly to 0.
                if (!sayRate(false)) retryRelease(drawn, surfaceGen, 0);
            } else if (more || later || following || probe.typing() || touching) {
                boolean typing = probe.typing();
                if (topRate > 0) {
                    if (sayRate(true)) {
                        moved = drawn;
                        if (!more && !later && !typing && !touching && rateSaid != 0) stillAfter(moved);
                    }
                    // (said for typing: its lapse watched on this surface, a new one's too, else the rate stays)
                    if (typing) watchTyping();
                } else if (wasPaced) {
                    if (!sayRate(false)) retryRelease(drawn, surfaceGen, 0);
                }
            } else if (wasPaced || paced > 0) {
                if (topRate > 0) {
                    if (sayRate(true)) {
                        moved = drawn;
                        if (rateSaid != 0) stillAfter(moved);
                    }
                } else {
                    if (!sayRate(false)) retryRelease(drawn, surfaceGen, 0);
                }
            } else if (rateSaid != 0) {
                stillAfter(moved);
            }
            if (stillDue) {
                // The frame the run-out second waited for: one that moved keeps the highest (its own countdown begun);
                // one that moved nothing lets it go now. Settling, a finger or typing leave it to the countdown.
                stillDue = false;
                if (moved == movedBefore && rateSaid != 0 && !pacedSaid && !touching && !probe.typing()
                        && !p.glSettling() && sayRate(false)) {
                    stillFrom = -1;
                }
            }
        }
        return pacedActive;
    }

    /** The surface says the display's highest rate, or nothing (drawing thread). */
    boolean sayRate(boolean on) {
        float topRate = probe.topRate();
        if (on && topRate <= 0) return false;
        if (sayRate(on ? topRate : 0)) {
            if (pacedSaid) pacedExitPending = true;
            pacedSaid = false;
            pacedActive = false;
            return true;
        }
        return false;
    }

    /**
     * Returns and clears whether a low-rate paced vote was exited before the current frame handed over
     * (e.g. via touch boost, typing, or settling recheck) so the transition swap strips LTPO ramp sleep.
     */
    boolean consumePacedExit() {
        boolean was = pacedExitPending;
        pacedExitPending = false;
        return was;
    }

    /** The surface says the display's rate {@code rate} (drawing thread; 0 nothing). */
    private boolean sayRate(float rate) {
        if (rate == rateSaid && !rateStale) return true;
        if (p.setRate(rate)) {
            rateSaid = rate;
            rateStale = false;
            return true;
        }
        return false;
    }

    /**
     * The surface went over to another display, physical mode or rotation with the surface kept (a foldable folded or
     * unfolded, the phone turned; MBView.readFramePeriod, drawing thread): the system may have dropped the rate it said on
     * the display before, so a rate said is said again, the display's highest as it is now (or the paced rate). Nothing
     * said stays nothing. Unlike {@link #surfaceReset} a gesture, typing or a motion's countdown under way is kept. If
     * saying it again fails, {@link #rateSaid} stays what was last said and the next rate said (a frame's, the
     * countdown's release) goes to the surface whatever it is. Not for the display's rate alone changing (LTPO).
     */
    void displayChanged() {
        if (rateSaid == 0 && !rateStale) return;
        rateStale = true;
        if (pacedSaid) {
            sayRate(rateSaid);
        } else if (probe.topRate() > 0 && rateSaid != 0) {
            sayRate(true);
        } else {
            sayRate(false);
        }
    }

    /** Exits a low-rate paced vote immediately if non-paced work became active (drawing thread). */
    void recheckRate() {
        if (!pacedSaid || !nonPacedActive()) return;
        if (probe.topRate() > 0) {
            if (sayRate(true)) {
                moved = ++drawn;
                if (rateSaid != 0) stillAfter(moved);
            }
        } else {
            if (!sayRate(false)) retryRelease(drawn, surfaceGen, 0);
        }
    }

    /** Bounded retry when releasing a paced vote via setRate(0) fails transiently (drawing thread). */
    private void retryRelease(int at, int gen, int attempts) {
        if (attempts >= 3) return;
        p.atNextVsyncOnDrawing(() -> {
            if (gen != surfaceGen || drawn != at || probe.hasAppWanted()
                    || probe.isTouching() || probe.typing() || rateSaid == 0) {
                return;
            }
            if (!sayRate(false)) retryRelease(at, gen, attempts + 1);
        });
    }

    /** Resets surface-bound rate state when the Surface is destroyed (drawing thread). */
    void surfaceReset() {
        surfaceGen++;
        prevExternal = false;
        rateSaid = 0;
        rateStale = false;
        pacedSaid = false;
        pacedExitPending = false;
        pacedActive = false;
        stillFrom = -1;
        stillDue = false;
        typingWatched = false;
    }

    /**
     * The motion that ended with frame {@code at} (drawing thread): no rate said once the display's highest rate's worth of
     * vsyncs (a second) passed with nothing moved since and no finger down, a frame asked for by then awaited first. A
     * frame drawn meanwhile that moves nothing (a spinner's step, a page's words coming in) does not keep it. Said at once
     * after the motion, the display went down to the rate the system picks from how often frames came (a spinner
     * stepping: 12-60 Hz on an OPPO Find N6), and the next flick's first frames stepped up through it at 83, 17, 17, 17
     * ms before 8.3 (2026-11-04: 5-8 frames at the start of every swipe, the app's own work 2-5 ms each): a list is
     * flicked again well within a second.
     */
    private void stillAfter(int at) {
        if (stillFrom == at) return;
        stillFrom = at;
        stillDue = false;
        stillFor(at, surfaceGen, Math.max(1, Math.round(probe.topRate())), 0);
    }

    private void stillFor(int at, int gen, int left, int failRetries) {
        p.atNextVsyncOnDrawing(() -> {
            if (gen != surfaceGen) return;
            if (moved != at || probe.isTouching() || probe.typing() || rateSaid == 0) {
                if (stillFrom == at) {
                    stillFrom = -1;
                    stillDue = false;
                }
                return;
            }
            if (p.glSettling()) {
                stillDue = false;
                stillFor(at, gen, Math.max(1, Math.round(probe.topRate())), 0);
                return;
            }
            if (left > 1) {
                stillFor(at, gen, left - 1, 0);
                return;
            }
            if (left == 1 && probe.hasAppWanted()) {
                // A frame on its way says whether anything moves (applyRate, stillDue): a motion's keeps the highest, a
                // step's (a spinner's, woken on every vsync or every 50 ms) lets it go or goes to its paced rate. Not
                // waited for again, nor let reset the second: a frame asked for on every vsync kept it from ever
                // running out. Let go at the next vsync if the frame never comes.
                stillDue = true;
                stillFor(at, gen, 0, failRetries);
                return;
            }
            stillDue = false;
            if (sayRate(false)) {
                stillFrom = -1;
            } else if (failRetries < 3) {
                stillFrom = at;
                stillFor(at, gen, 1, failRetries + 1);
            } else if (stillFrom == at) {
                stillFrom = -1;
            }
        });
    }

    /**
     * The field's typing begun or ended (drawing thread): the rate said or let go from now. Typing is a burst (keys
     * struck within {@link FramePacer#TYPING_BURST_NS}, or the keyboard moving), not the field's focus or the keyboard
     * being up: a page read with the field focused draws at what its frames need, paced or none. While it lasts a vsync
     * callback watches for it to lapse, so the rate is let go though no frame comes (no key struck since).
     */
    void typingChanged() {
        if (probe.typing()) {
            sayRate(true);
            watchTyping();
        } else if (rateSaid != 0) {
            stillAfter(moved);
        }
    }

    /** The typing burst's lapse watched on the current surface (drawing thread; once, however often asked). */
    private void watchTyping() {
        if (typingWatched) return;
        typingWatched = true;
        watchTyping(surfaceGen);
    }

    private void watchTyping(int gen) {
        p.atNextVsyncOnDrawing(() -> {
            if (gen != surfaceGen) return;
            if (probe.typing()) {
                watchTyping(gen);
                return;
            }
            typingWatched = false;
            typingChanged();
        });
    }
}
