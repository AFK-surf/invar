package android.media;

public class AudioAttributes {
    public static class Builder {
        private int usage;
        public Builder setUsage(int value) { usage = value; return this; }
        public AudioAttributes build() {
            if (usage != 13) throw new AssertionError("expected sonification");
            return new AudioAttributes();
        }
    }
}
