package dev.invar;

import android.app.Activity;
import android.content.Context;
import android.hardware.Sensor;
import android.hardware.SensorEvent;
import android.hardware.SensorEventListener;
import android.hardware.SensorManager;

/**
 * Device orientation / tilt stream via Android {@link SensorManager}
 * ({@link Sensor#TYPE_GAME_ROTATION_VECTOR}, fallback {@link Sensor#TYPE_ROTATION_VECTOR}).
 * Requires zero Android manifest permissions and delivers throttled (~60 Hz) pitch/roll/yaw
 * in radians aligned with iOS CoreMotion to {@code android_host.c}.
 */
final class Tilt {
    private static final int STATE_UNAVAILABLE = 4;
    private static final long MIN_INTERVAL_NS = 15_000_000L;

    private static boolean active;
    private static boolean paused;
    private static int generation;
    private static SensorManager manager;
    private static Sensor activeSensor;
    private static SensorEventListener listener;
    private static long lastSentNs;

    static synchronized boolean start(int gen) {
        stopLocked();
        Activity a = Host.activity;
        if (a == null) {
            Native.tiltState(STATE_UNAVAILABLE, gen);
            return false;
        }
        SensorManager sm = (SensorManager) a.getSystemService(Context.SENSOR_SERVICE);
        if (sm == null) {
            Native.tiltState(STATE_UNAVAILABLE, gen);
            return false;
        }
        Sensor sensor = sm.getDefaultSensor(Sensor.TYPE_GAME_ROTATION_VECTOR);
        if (sensor == null) {
            sensor = sm.getDefaultSensor(Sensor.TYPE_ROTATION_VECTOR);
        }
        if (sensor == null) {
            Native.tiltState(STATE_UNAVAILABLE, gen);
            return false;
        }
        final int sessionGen = gen;
        final float[] rot = new float[9];
        final float[] orient = new float[3];
        SensorEventListener l = new SensorEventListener() {
            @Override
            public void onSensorChanged(SensorEvent event) {
                if (event == null || event.values == null || event.values.length < 3) return;
                synchronized (Tilt.class) {
                    if (!active || sessionGen != generation) return;
                    long ts = event.timestamp;
                    if (lastSentNs != 0L && ts - lastSentNs < MIN_INTERVAL_NS) return;
                    lastSentNs = ts;
                }
                try {
                    SensorManager.getRotationMatrixFromVector(rot, event.values);
                    SensorManager.getOrientation(rot, orient);
                    // Align axes with iOS CMDeviceMotion (radians): pitch, roll, yaw.
                    double pitch = -orient[1];
                    double roll = orient[2];
                    double yaw = -orient[0];
                    Native.tiltSample(pitch, roll, yaw, sessionGen);
                } catch (Throwable ignored) {}
            }

            @Override
            public void onAccuracyChanged(Sensor s, int accuracy) {}
        };
        boolean ok = false;
        try {
            ok = sm.registerListener(l, sensor, SensorManager.SENSOR_DELAY_GAME, Host.main);
        } catch (Throwable ignored) {
            ok = false;
        }
        if (!ok) {
            Native.tiltState(STATE_UNAVAILABLE, gen);
            return false;
        }
        active = true;
        paused = false;
        generation = gen;
        manager = sm;
        activeSensor = sensor;
        listener = l;
        lastSentNs = 0L;
        return true;
    }

    static synchronized void onPause() {
        if (!active || paused) return;
        paused = true;
        SensorManager sm = manager;
        SensorEventListener l = listener;
        if (sm != null && l != null) {
            try { sm.unregisterListener(l); } catch (Throwable ignored) {}
        }
    }

    static synchronized void onResume() {
        if (!active || !paused) return;
        paused = false;
        SensorManager sm = manager;
        Sensor s = activeSensor;
        SensorEventListener l = listener;
        if (sm != null && s != null && l != null) {
            try {
                sm.registerListener(l, s, SensorManager.SENSOR_DELAY_GAME, Host.main);
            } catch (Throwable ignored) {}
        }
    }

    static synchronized void stop() {
        stopLocked();
    }

    private static void stopLocked() {
        active = false;
        paused = false;
        generation++;
        lastSentNs = 0L;
        SensorManager sm = manager;
        SensorEventListener l = listener;
        manager = null;
        activeSensor = null;
        listener = null;
        if (sm != null && l != null) {
            try { sm.unregisterListener(l); } catch (Throwable ignored) {}
        }
    }
}
