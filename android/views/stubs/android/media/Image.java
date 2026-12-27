package android.media;

import android.graphics.Rect;
import android.hardware.HardwareBuffer;
import java.nio.ByteBuffer;
import java.util.concurrent.atomic.AtomicInteger;

public class Image implements AutoCloseable {
    public static class Plane {
        private final ByteBuffer buffer;
        private final int rowStride;
        private final int pixelStride;

        public Plane(ByteBuffer buffer, int rowStride, int pixelStride) {
            this.buffer = buffer;
            this.rowStride = rowStride;
            this.pixelStride = pixelStride;
        }

        public ByteBuffer getBuffer() {
            return buffer;
        }

        public int getRowStride() {
            return rowStride;
        }

        public int getPixelStride() {
            return pixelStride;
        }
    }

    public static final AtomicInteger openCount = new AtomicInteger();
    public static final AtomicInteger closeCount = new AtomicInteger();

    private final int width;
    private final int height;
    private final Rect crop;
    private final long timestamp;
    private final HardwareBuffer hb;
    private final Plane[] planes;
    private boolean closed;
    private boolean hbTaken;

    public Image(int width, int height, Rect crop, long timestamp, HardwareBuffer hb, Plane[] planes) {
        this.width = width;
        this.height = height;
        this.crop = crop != null ? crop : new Rect(0, 0, width, height);
        this.timestamp = timestamp;
        this.hb = hb;
        this.planes = planes;
        openCount.incrementAndGet();
    }

    public static void resetCounters() {
        openCount.set(0);
        closeCount.set(0);
    }

    public int getWidth() {
        return width;
    }

    public int getHeight() {
        return height;
    }

    public Rect getCropRect() {
        return crop;
    }

    public long getTimestamp() {
        return timestamp;
    }

    public HardwareBuffer getHardwareBuffer() {
        hbTaken = true;
        return hb;
    }

    public Plane[] getPlanes() {
        return planes;
    }

    public boolean isClosed() {
        return closed;
    }

    @Override
    public void close() {
        if (!closed) {
            closed = true;
            closeCount.incrementAndGet();
            if (!hbTaken && hb != null) hb.close();
        }
    }
}
