package android.os.vibrator;

public final class VibratorEnvelopeEffectInfo {
    private final long min, max;
    private final int size;

    public VibratorEnvelopeEffectInfo(long min, long max, int size) {
        this.min = min;
        this.max = max;
        this.size = size;
    }

    public long getMinControlPointDurationMillis() { return min; }
    public long getMaxControlPointDurationMillis() { return max; }
    public int getMaxSize() { return size; }
}
