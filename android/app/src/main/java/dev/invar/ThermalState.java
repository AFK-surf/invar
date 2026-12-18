package dev.invar;

/**
 * Whether the device is slowed for its heat (glass drawn solid till it cools: Native.thermal), from three signals, any
 * one of them enough:
 *
 * <ul>
 *   <li><b>status</b>: PowerManager's thermal status moderate or worse (its listener, main thread);</li>
 *   <li><b>headroom</b>: PowerManager.getThermalHeadroom(10) (Android 11+), asked at most once per
 *       {@link #HEADROOM_EVERY_NS} (asked more often the system answers NaN), hot from {@link #HEADROOM_HOT} until it
 *       falls below {@link #HEADROOM_COOL}; NaN, infinite or negative (a device that does not say) changes nothing, 0
 *       (no throttling at all) is cool;</li>
 *   <li><b>step-down</b>: a high-refresh display held low while the app asks for its highest rate. Some devices throttle
 *       for heat by locking the display at 60 Hz (and dimming it) while their thermal status stays at none: a display
 *       that does 90 Hz or more, seen at 85 Hz or more by this process since it came on screen (so its rate is not
 *       locked low in the system's settings), held at 65 Hz or less for {@link #LOW_FOR_NS} of frames drawn while the
 *       app actively requests the display's highest rate (not a paced or idle vote that lets it go low), battery saver off and
 *       the system's peak refresh rate setting not at 65 Hz or less. Seen at 85 Hz or more again, it ends, as it does
 *       after {@link #STEP_DOWN_IDLE_NS} without a low stretch meeting that duration. Another
 *       display (a frame on another display id) starts it over.</li>
 * </ul>
 *
 * <p>No Android here: the activity and the view feed it what they read, with the time. Any thread: state access is
 * synchronized, and the {@link Sink} is told under the lock, only as the answer changes, so what it is told is in order.
 */
final class ThermalState {
    /** Told the answer as it changes (under the lock: it should only post). */
    interface Sink {
        void said(int cause, boolean hotChanged);
    }

    static final int CAUSE_STATUS = 1;
    static final int CAUSE_HEADROOM = 2;
    static final int CAUSE_STEP_DOWN = 4;
    static final long STEP_DOWN_IDLE_NS = 60_000_000_000L;

    /** PowerManager.THERMAL_STATUS_MODERATE. */
    static final int STATUS_MODERATE = 2;
    static final float HEADROOM_HOT = 0.85f, HEADROOM_COOL = 0.70f;
    static final long HEADROOM_EVERY_NS = 10_000_000_000L;
    /** A display's highest rate at least this is a high-refresh one (a 90 Hz mode may say 89.91). */
    static final float HIGH_TOP = 88f;
    /** A rate at least this seen: the display is not locked low by the user, and a step-down is over. */
    static final float HIGH_SEEN = 85f;
    /** A rate at most this while the highest is asked for counts toward a step-down. */
    static final float LOW = 65f;
    static final long LOW_FOR_NS = 4_000_000_000L;
    /** Frames further apart than this (nothing drawn between) start the low stretch again. */
    static final long LOW_GAP_NS = 500_000_000L;

    interface DiagSink {
        void changed(int flags, float peakRate);
    }

    private final Sink sink;
    private final DiagSink diagSink;
    private boolean peakObserved, peakReadOk;
    private float peakRateVal = -1f, lastPeak = -1f;
    private int lastFlags = -1;

    private boolean statusHot, headroomHot, stepDown;
    /** The mask the sink was last told (zero before any: Native's own start). */
    private int said;
    /** When headroom was last asked (-1 never). */
    private long headroomAt = -1;
    private boolean powerSave, userLockedLow;
    /** The display the frames were last on (-1 none yet). */
    private int displayId = -1;
    /** Seen at {@link #HIGH_SEEN} or more since on screen. */
    private boolean armed;
    /** Start of the low stretch (-1 none), and its last frame. */
    private long lowSince = -1, lowLast = -1;

    /** Last frame of a low stretch that met LOW_FOR_NS. Short bursts cannot renew a step-down. */
    private long stepDownConfirmedAt = -1;

    /** A top-rate vote can outlast motion or come from a single background wake. */
    static boolean askingTop(boolean activeHighDemand, float top, float said) {
        return activeHighDemand && top > 0 && said >= top - 0.5f;
    }

    ThermalState(Sink sink) {
        this(sink, null);
    }

    ThermalState(Sink sink, DiagSink diagSink) {
        this.sink = sink;
        this.diagSink = diagSink;
    }

    synchronized int diagFlags() {
        return (armed ? 1 : 0) | (powerSave ? 2 : 0) | (userLockedLow ? 4 : 0)
                | (peakObserved ? 8 : 0) | (peakReadOk ? 16 : 0);
    }

    synchronized float peakRateSetting() {
        return peakRateVal;
    }

    synchronized boolean isHot() {
        return cause() != 0;
    }

    synchronized int cause() {
        return (statusHot ? CAUSE_STATUS : 0) | (headroomHot ? CAUSE_HEADROOM : 0)
                | (stepDown ? CAUSE_STEP_DOWN : 0);
    }

    synchronized boolean stepDown() {
        return stepDown;
    }

    synchronized boolean armed() {
        return armed;
    }

    /** The thermal status (PowerManager.THERMAL_STATUS_*), as said. */
    synchronized void status(int status) {
        statusHot = status >= STATUS_MODERATE;
        tell();
    }

    /** Whether headroom may be asked now (once per {@link #HEADROOM_EVERY_NS}). */
    synchronized boolean headroomDue(long now) {
        return headroomAt < 0 || now - headroomAt >= HEADROOM_EVERY_NS;
    }

    /** Headroom as asked at {@code now} (whatever it answered: the ask counts toward the throttle). */
    synchronized void headroom(float h, long now) {
        headroomAt = now;
        expireStepDown(now);
        if (Float.isFinite(h) && h >= 0f) {
            if (h >= HEADROOM_HOT) headroomHot = true;
            else if (h < HEADROOM_COOL) headroomHot = false;
        }
        tell();
    }

    /** Battery saver on or off (it may hold the display low: no step-down while on). */
    synchronized void powerSave(boolean on) {
        powerSave = on;
        if (on) clearStepDown();
        tell();
    }

    /**
     * The system's peak refresh rate setting at 65 Hz or less (the user limiting the display): no step-down while so,
     * as for battery saver.
     */
    synchronized void userLockedLow(boolean on) {
        userLockedLow = on;
        if (on) clearStepDown();
        tell();
    }

    /**
     * The system's peak refresh rate setting as the host followed it: whether its observer is registered
     * ({@code observed}), whether it was read ({@code readOk}), and what it says ({@code peak}; 0 when unset: the
     * device's own default, no limit). Not followed or not read, a limit the user sets could not be told from heat:
     * no step-down then.
     */
    synchronized void userRateSetting(boolean observed, boolean readOk, float peak) {
        peakObserved = observed;
        peakReadOk = readOk;
        peakRateVal = readOk && Float.isFinite(peak) && peak >= 0f ? peak : -1f;
        userLockedLow(!observed || !readOk || (Float.isFinite(peak) && peak > 0f && peak <= LOW));
    }

    /**
     * Back on screen: the display's rate is verified again (the user may have locked it low while away), a step-down
     * only from a new low stretch after it is seen high.
     */
    synchronized void shown() {
        armed = false;
        clearStepDown();
        tell();
    }

    /**
     * A frame drawn (drawing thread) at {@code now} on display {@code display}: the display's rate as its vsyncs come
     * ({@code hz}), its highest ({@code top}), and whether the app actively requests that rate ({@code askingTop}).
     */
    synchronized void frame(int display, float hz, float top, boolean askingTop, long now) {
        expireStepDown(now);
        if (display != displayId) {
            displayId = display;
            armed = false;
            clearStepDown();
        }
        if (!(top >= HIGH_TOP) || !(hz > 0)) {
            if (!(top >= HIGH_TOP)) {
                armed = false;
                clearStepDown();
            }
            tell();
            return;
        }
        if (hz >= HIGH_SEEN) {
            armed = true;
            clearStepDown();
        } else if (armed && askingTop && !powerSave && !userLockedLow && hz <= LOW) {
            if (lowSince < 0 || now - lowLast > LOW_GAP_NS) lowSince = now;
            lowLast = now;
            if (now - lowSince >= LOW_FOR_NS) {
                stepDown = true;
                stepDownConfirmedAt = now;
            }
        } else {
            lowSince = -1;
        }
        tell();
    }

    private void clearStepDown() {
        stepDown = false;
        lowSince = lowLast = stepDownConfirmedAt = -1;
    }

    private void expireStepDown(long now) {
        if (stepDown && stepDownConfirmedAt >= 0 && now - stepDownConfirmedAt >= STEP_DOWN_IDLE_NS) clearStepDown();
    }

    private void tell() {
        if (diagSink != null) {
            int flags = diagFlags();
            if (flags != lastFlags || peakRateVal != lastPeak) {
                lastFlags = flags;
                lastPeak = peakRateVal;
                diagSink.changed(flags, peakRateVal);
            }
        }
        int mask = cause();
        if (mask == said) return;
        boolean hotChanged = (mask != 0) != (said != 0);
        said = mask;
        sink.said(mask, hotChanged);
    }
}
