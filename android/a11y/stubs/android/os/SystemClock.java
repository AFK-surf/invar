package android.os;

public final class SystemClock {
    public static long nowMs = 1000L;

    public static long uptimeMillis() {
        return nowMs;
    }
}
