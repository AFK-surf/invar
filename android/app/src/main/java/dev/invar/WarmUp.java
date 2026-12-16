package dev.invar;

import android.graphics.Paint;
import android.graphics.Rect;
import android.graphics.Typeface;
import android.icu.text.BreakIterator;
import android.opengl.EGL14;
import android.opengl.EGLDisplay;

/**
 * What the drawing thread would otherwise do for the first time inside the app's first frames, done as the app starts,
 * on a thread of its own, while the system makes the activity and lays its window out: the GPU's driver loaded and its
 * display set up (EGL: GLSurfaceView's own then finds it so; the driver's libraries and their symbols loaded), ICU
 * grapheme break rules and Android's Minikin/Skia font fallback caches primed without contending on {@link MBText}'s
 * class lock, and whether there is an H.264 decoder here (Streams.h264Here: the system's codecs listed, asked as a
 * page that may show a screen is built). Once a run.
 */
final class WarmUp {
    private static boolean started;

    /**
     * Primes Android's process-wide ICU grapheme break table and Minikin/HarfBuzz/Skia font fallback caches using
     * strictly thread-local objects (never touching {@link MBText}'s {@code <clinit>} or {@code synchronized} lock,
     * avoiding priority inversion with the app thread).
     */
    private static void warmUpTextEngine() {
        try {
            BreakIterator bi = BreakIterator.getCharacterInstance();
            bi.setText("Aa\u4eca\u592901");
            bi.first();
            bi.next();
            Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);
            p.setTextSize(42f);
            char[] sample = "Aa\u4eca\u592901".toCharArray();
            float[] widths = new float[sample.length];
            Rect bounds = new Rect();
            int[] weights = {400, 500, 600};
            for (int w : weights) {
                p.setTypeface(Typeface.create(Typeface.DEFAULT, w, false));
                p.getTextRunAdvances(sample, 0, sample.length, 0, sample.length, false, widths, 0);
                if (w == 400) p.getTextBounds(sample, 0, sample.length, bounds);
            }
        } catch (Throwable ignored) {
            // Best-effort warmup; the app thread initializes lazily on demand.
        }
    }

    static void start() {
        if (started) return;
        started = true;
        Thread t = new Thread(() -> {
            android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_BACKGROUND);
            EGLDisplay d = EGL14.eglGetDisplay(EGL14.EGL_DEFAULT_DISPLAY);
            int[] version = new int[2];
            if (d != EGL14.EGL_NO_DISPLAY) EGL14.eglInitialize(d, version, 0, version, 1);
            warmUpTextEngine();
            Streams.h264Here();
        }, "invar-warm-up");
        t.start();
    }
}
