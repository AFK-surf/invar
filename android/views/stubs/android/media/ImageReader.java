package android.media;

import android.os.Handler;
import android.view.Surface;
import java.util.ArrayList;
import java.util.List;

public class ImageReader implements AutoCloseable {
    public interface OnImageAvailableListener {
        void onImageAvailable(ImageReader reader);
    }

    public static final List<ImageReader> created = new ArrayList<>();
    public static int openCount;
    public static int closeCount;
    public static RuntimeException failUsageNewInstance;
    public static RuntimeException failDefaultNewInstance;

    public final int width;
    public final int height;
    public final int format;
    public final int maxImages;
    public final long usage;
    public final boolean usedDefaultFactory;
    private final Surface surface = new Surface();
    private OnImageAvailableListener listener;
    private Image latest;
    private boolean closed;

    private ImageReader(int width, int height, int format, int maxImages, long usage, boolean usedDefaultFactory) {
        this.width = width;
        this.height = height;
        this.format = format;
        this.maxImages = maxImages;
        this.usage = usage;
        this.usedDefaultFactory = usedDefaultFactory;
        created.add(this);
        openCount++;
    }

    public static void reset() {
        created.clear();
        openCount = 0;
        closeCount = 0;
        failUsageNewInstance = null;
        failDefaultNewInstance = null;
    }

    public static ImageReader newInstance(int width, int height, int format, int maxImages) {
        if (failDefaultNewInstance != null) throw failDefaultNewInstance;
        return new ImageReader(width, height, format, maxImages, 0L, true);
    }

    public static ImageReader newInstance(int width, int height, int format, int maxImages, long usage) {
        if (failUsageNewInstance != null) throw failUsageNewInstance;
        return new ImageReader(width, height, format, maxImages, usage, false);
    }

    public Surface getSurface() {
        return surface;
    }

    public void setOnImageAvailableListener(OnImageAvailableListener listener, Handler handler) {
        this.listener = listener;
    }

    public boolean hasListener() {
        return listener != null;
    }

    public boolean isClosed() {
        return closed;
    }

    public void enqueue(Image img) {
        if (latest != null) latest.close();
        latest = img;
        if (listener != null) listener.onImageAvailable(this);
    }

    public Image acquireLatestImage() {
        if (closed) throw new IllegalStateException("ImageReader closed");
        Image img = latest;
        latest = null;
        return img;
    }

    @Override
    public void close() {
        if (!closed) {
            closed = true;
            closeCount++;
            if (latest != null) {
                latest.close();
                latest = null;
            }
            surface.release();
        }
    }
}
