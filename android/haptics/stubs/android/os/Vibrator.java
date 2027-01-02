package android.os;

import android.media.AudioAttributes;
import android.os.vibrator.VibratorEnvelopeEffectInfo;

public class Vibrator {
    public boolean present = true, envelopes, touch;
    public int unsupported = -1, probes;
    public RuntimeException failure;
    public VibrationEffect effect;

    public VibratorEnvelopeEffectInfo info = new VibratorEnvelopeEffectInfo(10, 1000, 16);
    public VibratorEnvelopeEffectInfo getEnvelopeEffectInfo() { return info; }
    public boolean hasVibrator() { return present; }
    public boolean areEnvelopeEffectsSupported() { probes++; return envelopes; }
    public boolean areAllPrimitivesSupported(int... ids) {
        for (int id : ids) if (unsupported == id || unsupported == 0) return false;
        return true;
    }
    public void vibrate(VibrationEffect value, AudioAttributes attrs) { play(value); }
    public void vibrate(VibrationEffect value, VibrationAttributes attrs) { touch = true; play(value); }
    private void play(VibrationEffect value) {
        if (effect != null) throw new AssertionError("duplicate vibration");
        if (failure != null) throw failure;
        effect = value;
    }
}
