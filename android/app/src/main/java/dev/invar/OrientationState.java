package dev.invar;

/**
 * Orientation overrides kept across pre-Activity calls, Activity recreation, and fold/configuration changes.
 * No android.* imports here so android/host/OrientationStateTest.java runs on a plain JDK.
 */
final class OrientationState {
    /** Leave orientation unchanged (e.g. OverActivity while another Activity asked for sideways). */
    static final int MODE_KEEP = -1;
    /** Follow device upright rule (Host.upright: portrait on phones, unspecified on tablets). */
    static final int MODE_UPRIGHT = 0;
    /** Let a phone rotate as held (ActivityInfo.SCREEN_ORIENTATION_USER). */
    static final int MODE_USER = 1;
    /** Lock landscape for a film (ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE). */
    static final int MODE_SIDEWAYS = 2;

    private volatile boolean sideways;
    private volatile boolean turnable;
    private volatile boolean systemBarsHidden;

    void setSystemBarsHidden(boolean hidden) {
        systemBarsHidden = hidden;
    }

    void setSideways(boolean on) {
        sideways = on;
    }

    void setTurnable(boolean on) {
        turnable = on;
    }

    boolean sideways() {
        return sideways;
    }

    boolean turnable() {
        return turnable;
    }

    /** Effective orientation policy: sideways takes priority over turnable and device upright default. */
    int mode() {
        return modeFor(false);
    }

    /**
     * Effective orientation policy for an Activity ({@code over} is {@code MainActivity.over()}).
     * An overlay share sheet must not inherit sideways landscape locking from the underlying Activity.
     */
    int modeFor(boolean over) {
        if (sideways) return over ? MODE_KEEP : MODE_SIDEWAYS;
        if (turnable) return MODE_USER;
        return MODE_UPRIGHT;
    }

    /** Either request keeps the bars hidden on the main window, never on a share sheet. */
    boolean hidesSystemBars(boolean over) {
        return !over && (sideways || systemBarsHidden);
    }
}
