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
 *       surface says the display's highest rate (not a paced or idle vote that lets it go low), battery saver off and
 *       the system's peak refresh rate setting not at 65 Hz or less. Seen at 85 Hz or more again, it is over; another
 *       display (a frame on another display id) starts it over.</li>
 * </ul>
 *
 * <p>No Android here: the activity and the view feed it what they read, with the time. Any thread: every method is
 * synchronized, and the {@link Sink} is told under the lock, only as the answer changes, so what it is told is in order.
 */
final class ThermalState {
    /** Told the answer as it changes (under the lock: it should only post). */
    interface Sink {
        void said(boolean hot);
    }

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

    private final Sink sink;

    private boolean statusHot, headroomHot, stepDown;
    /** The answer the sink was last told (false before any: Native's own start). */
    private boolean said;
    /** When headroom was last asked (-1 never). */
    private long headroomAt = -1;
    private boolean powerSave, userLockedLow;
    /** The display the frames were last on (-1 none yet). */
    private int displayId = -1;
    /** Seen at {@link #HIGH_SEEN} or more since on screen. */
    private boolean armed;
    /** Start of the low stretch (-1 none), and its last frame. */
    private long lowSince = -1, lowLast = -1;

    ThermalState(Sink sink) {
        this.sink = sink;
    }

    synchronized boolean isHot() {
        return statusHot || headroomHot || stepDown;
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
        if (Float.isNaN(h) || Float.isInfinite(h) || h < 0f) return;
        if (h >= HEADROOM_HOT) headroomHot = true;
        else if (h < HEADROOM_COOL) headroomHot = false;
        tell();
    }

    /** Battery saver on or off (it may hold the display low: no step-down while on). */
    synchronized void powerSave(boolean on) {
        powerSave = on;
        if (on) {
            stepDown = false;
            lowSince = -1;
        }
        tell();
    }

    /**
     * The system's peak refresh rate setting at 65 Hz or less (the user limiting the display): no step-down while so,
     * as for battery saver.
     */
    synchronized void userLockedLow(boolean on) {
        userLockedLow = on;
        if (on) {
            stepDown = false;
            lowSince = -1;
        }
        tell();
    }

    /**
     * The system's peak refresh rate setting as the host followed it: whether its observer is registered
     * ({@code observed}), whether it was read ({@code readOk}), and what it says ({@code peak}; 0 when unset: the
     * device's own default, no limit). Not followed or not read, a limit the user sets could not be told from heat:
     * no step-down then.
     */
    synchronized void userRateSetting(boolean observed, boolean readOk, float peak) {
        userLockedLow(!observed || !readOk || (Float.isFinite(peak) && peak > 0f && peak <= LOW));
    }

    /**
     * Back on screen: the display's rate is verified again (the user may have locked it low while away), a step-down
     * only from a new low stretch after it is seen high.
     */
    synchronized void shown() {
        armed = false;
        stepDown = false;
        lowSince = -1;
        lowLast = -1;
        tell();
    }

    /**
     * A frame drawn (drawing thread) at {@code now} on display {@code display}: the display's rate as its vsyncs come
     * ({@code hz}), its highest ({@code top}), and whether the surface says that highest now ({@code askingTop}).
     */
    synchronized void frame(int display, float hz, float top, boolean askingTop, long now) {
        if (display != displayId) {
            displayId = display;
            armed = false;
            stepDown = false;
            lowSince = -1;
        }
        if (!(top >= HIGH_TOP) || !(hz > 0)) {
            if (!(top >= HIGH_TOP)) {
                armed = false;
                stepDown = false;
                lowSince = -1;
            }
            tell();
            return;
        }
        if (hz >= HIGH_SEEN) {
            armed = true;
            stepDown = false;
            lowSince = -1;
        } else if (armed && askingTop && !powerSave && !userLockedLow && hz <= LOW) {
            if (lowSince < 0 || now - lowLast > LOW_GAP_NS) lowSince = now;
            lowLast = now;
            if (now - lowSince >= LOW_FOR_NS) stepDown = true;
        } else {
            lowSince = -1;
        }
        tell();
    }

    private void tell() {
        boolean hot = statusHot || headroomHot || stepDown;
        if (hot == said) return;
        said = hot;
        sink.said(hot);
    }
}
