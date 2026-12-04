package dev.invar;

import android.Manifest;
import android.app.Activity;
import android.content.pm.PackageManager;
import android.media.AudioFormat;
import android.media.AudioRecord;
import android.media.MediaRecorder;

/**
 * Live microphone capture via Android {@link AudioRecord} feeding the native DSP snapshot in
 * {@code android_host.c} ({@code Native.micPcm} / {@code Native.micState}).
 * Start and stop never block the caller (app/render) thread; teardown runs off-thread.
 */
final class Mic {
    /** Permission request code routed from {@link MainActivity#onRequestPermissionsResult}. */
    static final int ASK = 0x7102;

    private static final int STATE_ACTIVE = 2;
    private static final int STATE_DENIED = 3;
    private static final int STATE_UNAVAILABLE = 4;
    private static final int STATE_ERROR = 5;

    private static boolean active;
    private static int generation;
    private static AudioRecord recorder;

    private static boolean hasPermission(Activity a) {
        return a.checkSelfPermission(Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED;
    }

    static synchronized boolean start(int bands, int gen) {
        stopLocked();
        Activity a = Host.activity;
        if (a == null) {
            Native.micState(STATE_UNAVAILABLE, gen);
            return false;
        }
        active = true;
        generation = gen;
        if (!hasPermission(a)) {
            Host.main.post(() -> {
                synchronized (Mic.class) {
                    if (!active || gen != generation) return;
                }
                a.requestPermissions(new String[] {Manifest.permission.RECORD_AUDIO}, ASK);
            });
            return true;
        }
        startCaptureLocked(gen);
        return true;
    }

    static synchronized void stop() {
        stopLocked();
    }

    static synchronized void answered(boolean granted) {
        if (!active) return;
        final int gen = generation;
        if (granted) {
            startCaptureLocked(gen);
        } else {
            active = false;
            Native.micState(STATE_DENIED, gen);
        }
    }

    private static void stopLocked() {
        active = false;
        generation++;
        final AudioRecord r = recorder;
        recorder = null;
        if (r != null) {
            // Release AudioRecord off the app/render thread so stop() is non-blocking.
            Thread stopper = new Thread(() -> {
                try { r.stop(); } catch (Throwable ignored) {}
                try { r.release(); } catch (Throwable ignored) {}
            }, "invar-mic-stop");
            stopper.setDaemon(true);
            stopper.start();
        }
    }

    private static void startCaptureLocked(final int gen) {
        Thread t = new Thread(() -> runCapture(gen), "invar-mic");
        t.setDaemon(true);
        t.start();
    }

    private static void runCapture(final int gen) {
        int[] rates = new int[] {48000, 44100, 16000};
        AudioRecord rec = null;
        int chosenRate = 0;
        for (int rate : rates) {
            int minBuf = AudioRecord.getMinBufferSize(rate, AudioFormat.CHANNEL_IN_MONO, AudioFormat.ENCODING_PCM_16BIT);
            if (minBuf <= 0) continue;
            int bufBytes = Math.max(minBuf, 2048);
            try {
                AudioRecord cand = new AudioRecord(
                        MediaRecorder.AudioSource.MIC,
                        rate,
                        AudioFormat.CHANNEL_IN_MONO,
                        AudioFormat.ENCODING_PCM_16BIT,
                        bufBytes);
                if (cand.getState() == AudioRecord.STATE_INITIALIZED) {
                    rec = cand;
                    chosenRate = rate;
                    break;
                }
                cand.release();
            } catch (SecurityException se) {
                synchronized (Mic.class) {
                    if (active && gen == generation) {
                        active = false;
                        Native.micState(STATE_DENIED, gen);
                    }
                }
                return;
            } catch (Throwable ignored) {}
        }
        if (rec == null) {
            synchronized (Mic.class) {
                if (active && gen == generation) {
                    active = false;
                    Native.micState(STATE_UNAVAILABLE, gen);
                }
            }
            return;
        }
        synchronized (Mic.class) {
            if (!active || gen != generation) {
                try { rec.release(); } catch (Throwable ignored) {}
                return;
            }
            recorder = rec;
        }
        try {
            rec.startRecording();
        } catch (SecurityException se) {
            cleanup(gen, rec, STATE_DENIED);
            return;
        } catch (Throwable t) {
            cleanup(gen, rec, STATE_ERROR);
            return;
        }
        boolean shouldRelease = false;
        synchronized (Mic.class) {
            if (!active || gen != generation) {
                shouldRelease = cleanupDetachLocked(gen, rec, 0);
            } else {
                Native.micState(STATE_ACTIVE, gen);
            }
        }
        if (shouldRelease) {
            releaseRecordOffLock(rec);
            return;
        }
        synchronized (Mic.class) {
            if (!active || gen != generation) return;
        }
        short[] buf = new short[512];
        while (true) {
            synchronized (Mic.class) {
                if (!active || gen != generation) break;
            }
            int n = rec.read(buf, 0, buf.length);
            if (n > 0) {
                Native.micPcm(buf, n, chosenRate, gen);
            } else if (n < 0) {
                cleanup(gen, rec, STATE_ERROR);
                return;
            }
        }
        cleanup(gen, rec, 0);
    }

    private static void cleanup(int gen, AudioRecord rec, int errorState) {
        boolean owned;
        synchronized (Mic.class) {
            owned = cleanupDetachLocked(gen, rec, errorState);
        }
        if (owned) releaseRecordOffLock(rec);
    }

    private static boolean cleanupDetachLocked(int gen, AudioRecord rec, int errorState) {
        boolean owned = (recorder == rec);
        if (owned) recorder = null;
        if (errorState != 0 && active && gen == generation) {
            active = false;
            Native.micState(errorState, gen);
        }
        return owned;
    }

    private static void releaseRecordOffLock(AudioRecord rec) {
        try { rec.stop(); } catch (Throwable ignored) {}
        try { rec.release(); } catch (Throwable ignored) {}
    }
}
