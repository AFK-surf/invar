package dev.invar;

/**
 * What a frame asks of the system's settings and input devices (Host.reduceMotion, Host.increaseContrast,
 * Host.nativePointing, Host.keyboard), kept in memory and changed only on the main thread as the system says it changed
 * (a ContentObserver on the animator duration scale, UiModeManager's contrast listener, InputManager's device listener,
 * MainActivity.onResume): a frame reads a field, never a binder call. No android.* here, so
 * android/host/HostInputCacheTest.java runs it on a plain JDK.
 */
final class HostInputCache {
    /** Motion reduced (1) where the system's animator duration scale is 0 (animations off), else 0. */
    private volatile int reduceMotion;
    /** More contrast asked for (1): the system's colour contrast over its default, else 0. */
    private volatile int increaseContrast;
    /** Keyboard and mouse (2) where a mouse or a touchpad is among the input devices, else touch (1). */
    private volatile int nativePointing = 1;
    /** A physical keyboard of letters among the input devices (1), else 0. */
    private volatile int keyboard;

    /** Motion reduced for an animator duration scale: only 0 (or -0) is off; NaN, negative and any other scale are not. */
    static int reduceMotionFromScale(float scale) {
        return scale == 0f ? 1 : 0;
    }

    /** The animator duration scale read again: whether motion reduced changed (a frame asked for only then). */
    synchronized boolean updateReduceMotion(float scale) {
        int next = reduceMotionFromScale(scale);
        if (next == reduceMotion) return false;
        reduceMotion = next;
        return true;
    }

    /** More contrast (1) for a colour contrast as the system says it (-1 to 1: 0 its default, 0.5 medium, 1 high). */
    static int increaseContrastFromLevel(float level) {
        return level > 0f ? 1 : 0;
    }

    /** The colour contrast told: whether more contrast changed (a frame asked for only then). */
    synchronized boolean updateContrast(float level) {
        int next = increaseContrastFromLevel(level);
        if (next == increaseContrast) return false;
        increaseContrast = next;
        return true;
    }

    /**
     * The input devices looked at again: whether what a frame reads changed from what it read until now (the defaults,
     * touch and no keyboard, before any look succeeded), so a frame is asked for only then.
     */
    synchronized boolean updateInputDevices(boolean hasMouseOrTouchpad, boolean hasAlphaKeyboard) {
        int pointing = hasMouseOrTouchpad ? 2 : 1;
        int keys = hasAlphaKeyboard ? 1 : 0;
        if (pointing == nativePointing && keys == keyboard) return false;
        nativePointing = pointing;
        keyboard = keys;
        return true;
    }

    int reduceMotion() {
        return reduceMotion;
    }

    int increaseContrast() {
        return increaseContrast;
    }

    int nativePointing() {
        return nativePointing;
    }

    int keyboard() {
        return keyboard;
    }
}
