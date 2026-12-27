package android.hardware;

import java.util.concurrent.atomic.AtomicInteger;

public class HardwareBuffer implements AutoCloseable {
    public static final long USAGE_CPU_READ_OFTEN = 3L;
    public static final long USAGE_GPU_SAMPLED_IMAGE = 1L << 8;
    public static final long USAGE_GPU_COLOR_OUTPUT = 1L << 9;

    public static final AtomicInteger openCount = new AtomicInteger();
    public static final AtomicInteger closeCount = new AtomicInteger();

    public final int tag;
    private boolean closed;

    public HardwareBuffer() {
        this(0);
    }

    public HardwareBuffer(int tag) {
        this.tag = tag;
        openCount.incrementAndGet();
    }

    public static void resetCounters() {
        openCount.set(0);
        closeCount.set(0);
    }

    public boolean isClosed() {
        return closed;
    }

    @Override
    public void close() {
        if (!closed) {
            closed = true;
            closeCount.incrementAndGet();
        }
    }
}
