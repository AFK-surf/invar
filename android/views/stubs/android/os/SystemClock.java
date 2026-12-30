package android.os;

public final class SystemClock {
    private static long now = 1000L;

    private SystemClock() {}

    public static long uptimeMillis() {
        return ++now;
    }
}
