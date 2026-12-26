package dev.invar;

/**
 * What a frame reads of the system (HostInputCache): motion reduced only at an animator duration scale of 0, the input
 * devices' defaults (touch, no keyboard) until a scan succeeds, and a change told (a frame asked for) only where what a
 * frame reads changed, the first scan included.
 */
public final class HostInputCacheTest {
    private static int failed;

    private static void check(boolean ok, String what) {
        if (ok) return;
        failed++;
        StackTraceElement at = new Throwable().getStackTrace()[1];
        System.err.println("HostInputCacheTest.java:" + at.getLineNumber() + ": failed: " + what);
    }

    private static void eq(int got, int want, String what) {
        check(got == want, what + ": got " + got + ", want " + want);
    }

    public static void main(String[] args) {
        // the animator duration scale: only 0 is animations off
        eq(HostInputCache.reduceMotionFromScale(0f), 1, "scale 0: motion reduced");
        eq(HostInputCache.reduceMotionFromScale(-0f), 1, "scale -0: motion reduced");
        eq(HostInputCache.reduceMotionFromScale(1f), 0, "scale 1: motion");
        eq(HostInputCache.reduceMotionFromScale(0.5f), 0, "scale 0.5: motion");
        eq(HostInputCache.reduceMotionFromScale(10f), 0, "scale 10: motion");
        eq(HostInputCache.reduceMotionFromScale(Float.NaN), 0, "scale NaN: motion");
        eq(HostInputCache.reduceMotionFromScale(-1f), 0, "scale -1: motion");
        eq(HostInputCache.reduceMotionFromScale(Float.MIN_VALUE), 0, "smallest positive scale: motion");

        // defaults, before anything is read
        HostInputCache c = new HostInputCache();
        eq(c.reduceMotion(), 0, "default reduceMotion");
        eq(c.nativePointing(), 1, "default nativePointing (touch)");
        eq(c.keyboard(), 0, "default keyboard");

        // reduce motion: a change told only where the value moves
        check(!c.updateReduceMotion(1f), "scale 1 over default 0: no change");
        check(!c.updateReduceMotion(0.5f), "scale 0.5: still motion, no change");
        check(c.updateReduceMotion(0f), "scale 0: motion reduced, changed");
        eq(c.reduceMotion(), 1, "reduceMotion after scale 0");
        check(!c.updateReduceMotion(-0f), "scale -0 after 0: no change");
        check(c.updateReduceMotion(Float.NaN), "NaN after 0: motion again, changed");
        eq(c.reduceMotion(), 0, "reduceMotion after NaN");
        check(!c.updateReduceMotion(-1f), "negative after NaN: no change");
        check(c.updateReduceMotion(-0f), "-0 after negative: motion reduced, changed");

        // colour contrast (Android 14 on: -1 to 1, 0 its default, 0.5 medium, 1 high): asked for only over the default
        eq(HostInputCache.increaseContrastFromLevel(0f), 0, "contrast 0: its default");
        eq(HostInputCache.increaseContrastFromLevel(0.5f), 1, "contrast 0.5: medium");
        eq(HostInputCache.increaseContrastFromLevel(1f), 1, "contrast 1: high");
        eq(HostInputCache.increaseContrastFromLevel(-1f), 0, "contrast -1: less");
        eq(HostInputCache.increaseContrastFromLevel(Float.NaN), 0, "contrast NaN");
        eq(c.increaseContrast(), 0, "default increaseContrast");
        check(!c.updateContrast(0f), "contrast 0 over the default: no change");
        check(c.updateContrast(0.5f), "contrast to medium: changed");
        eq(c.increaseContrast(), 1, "increaseContrast at medium");
        check(!c.updateContrast(1f), "contrast to high: still more, no change");
        check(c.updateContrast(0f), "contrast back: changed");

        // a first scan that failed (no update): the defaults read again and again, unchanged
        HostInputCache failedScan = new HostInputCache();
        for (int i = 0; i < 3; i++) {
            eq(failedScan.nativePointing(), 1, "no scan yet: touch");
            eq(failedScan.keyboard(), 0, "no scan yet: no keyboard");
        }
        // then a scan succeeds (a device plugged in, or onResume) finding a mouse and a keyboard: told, a frame asked for
        check(failedScan.updateInputDevices(true, true), "first good scan after a failed one (mouse + keyboard): changed");
        eq(failedScan.nativePointing(), 2, "mouse -> 2");
        eq(failedScan.keyboard(), 1, "keyboard -> 1");
        // only a mouse, or only a keyboard, first: each told against the defaults
        HostInputCache mouseFirst = new HostInputCache();
        check(mouseFirst.updateInputDevices(true, false), "first scan (mouse only): changed from touch");
        eq(mouseFirst.nativePointing(), 2, "mouse first -> 2");
        eq(mouseFirst.keyboard(), 0, "mouse first: no keyboard");
        HostInputCache keysFirst = new HostInputCache();
        check(keysFirst.updateInputDevices(false, true), "first scan (keyboard only): changed from no keyboard");
        eq(keysFirst.nativePointing(), 1, "keyboard first: touch");
        eq(keysFirst.keyboard(), 1, "keyboard first -> 1");
        // touch only, the defaults: no frame owed
        HostInputCache touch = new HostInputCache();
        check(!touch.updateInputDevices(false, false), "first scan (touch only): same as the defaults, no change");
        eq(touch.nativePointing(), 1, "touch only -> 1");
        eq(touch.keyboard(), 0, "touch only -> 0");

        // after it: the same again is no change, each value on its own and both together are
        HostInputCache d = new HostInputCache();
        check(!d.updateInputDevices(false, false), "touch again: no change");
        check(d.updateInputDevices(true, false), "a mouse comes: changed");
        eq(d.nativePointing(), 2, "mouse -> 2");
        eq(d.keyboard(), 0, "keyboard untouched by the mouse");
        check(!d.updateInputDevices(true, false), "mouse again: no change");
        check(d.updateInputDevices(true, true), "a keyboard comes: changed");
        eq(d.nativePointing(), 2, "pointing untouched by the keyboard");
        eq(d.keyboard(), 1, "keyboard -> 1");
        check(d.updateInputDevices(false, false), "both go together: changed");
        eq(d.nativePointing(), 1, "both gone: touch");
        eq(d.keyboard(), 0, "both gone: no keyboard");
        check(d.updateInputDevices(true, true), "both come together: changed");
        check(d.updateInputDevices(false, true), "the mouse goes alone: changed");
        eq(d.nativePointing(), 1, "mouse gone: touch");
        eq(d.keyboard(), 1, "keyboard stays");
        check(d.updateInputDevices(false, false), "the keyboard goes alone: changed");
        eq(d.keyboard(), 0, "keyboard gone");
        check(!d.updateInputDevices(false, false), "same again: no change");
        // reduce motion is apart from the input devices
        eq(d.reduceMotion(), 0, "input devices leave reduceMotion alone");

        if (failed > 0) {
            System.err.println("HostInputCacheTest: " + failed + " failed");
            System.exit(1);
        }
        System.out.println("HostInputCacheTest: ok");
    }
}
