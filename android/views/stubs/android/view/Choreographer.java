package android.view;

import java.util.ArrayDeque;
import java.util.Deque;

public final class Choreographer {
    public interface FrameCallback {
        void doFrame(long frameTimeNanos);
    }

    private static final Choreographer INSTANCE = new Choreographer();
    private final Deque<FrameCallback> callbacks = new ArrayDeque<>();

    private Choreographer() {}

    public static Choreographer getInstance() {
        return INSTANCE;
    }

    public void postFrameCallback(FrameCallback cb) {
        if (cb != null) callbacks.addLast(cb);
    }

    public void drain() {
        int limit = callbacks.size();
        for (int i = 0; i < limit; i++) {
            FrameCallback cb = callbacks.pollFirst();
            if (cb != null) cb.doFrame(0L);
        }
    }

    public void clear() {
        callbacks.clear();
    }
}
