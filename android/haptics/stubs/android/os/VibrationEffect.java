package android.os;

public class VibrationEffect {
    public int count, firstId;
    public float peak, sharpness;
    public final java.util.List<Long> durations = new java.util.ArrayList<>();
    public static boolean failBuild;

    public static Composition startComposition() { return new Composition(); }

    public static class Composition {
        private final VibrationEffect effect = new VibrationEffect();
        public Composition addPrimitive(int id, float scale, int delay) {
            if (scale <= 0 || scale > 1 || (effect.count == 0 ? delay != 0 : delay <= 0))
                throw new AssertionError("invalid primitive");
            if (effect.count++ == 0) effect.firstId = id;
            effect.peak = Math.max(effect.peak, scale);
            return this;
        }
        public VibrationEffect compose() { return effect; }
    }

    public static class BasicEnvelopeBuilder {
        private final VibrationEffect effect = new VibrationEffect();
        private float last;
        public BasicEnvelopeBuilder addControlPoint(float intensity, float sharpness, long duration) {
            if (intensity < 0 || intensity > 1 || sharpness < 0 || sharpness > 1 || duration <= 0)
                throw new AssertionError("invalid control point");
            effect.durations.add(duration);
            if (intensity > 0) effect.count++;
            effect.peak = Math.max(effect.peak, intensity);
            effect.sharpness = sharpness;
            last = intensity;
            return this;
        }
        public VibrationEffect build() {
            if (effect.durations.isEmpty()) throw new IllegalStateException("empty envelope");
            if (failBuild) throw new IllegalArgumentException();
            if (last != 0) throw new AssertionError("envelope did not end at rest");
            return effect;
        }
    }
}
