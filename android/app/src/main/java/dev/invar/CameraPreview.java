package dev.invar;

/** Upright preview configuration for one opening and display orientation, compared by identity. */
final class CameraPreview {
    /** Notifications and the GL cursor belong to a single producer surface. */
    static final class Frames {
        private volatile int arrived; // main thread
        private int consumed; // GL thread

        void arrive() {
            arrived++;
        }

        void consume(int count) {
            consumed += count;
        }
    }

    final int width, height, rotation;
    private final Frames frames;
    final boolean front;

    CameraPreview(int sensorWidth, int sensorHeight, int rotation, boolean front, Frames frames) {
        this.frames = frames;
        this.rotation = rotation;
        this.front = front;
        boolean turned = CameraLuma.swapsAxes(rotation);
        width = turned ? sensorHeight : sensorWidth;
        height = turned ? sensorWidth : sensorHeight;
    }

    /** Only notifications from the surface producing this preview may be consumed. */
    int pendingFrames(Frames source) {
        return frames == source ? frames.arrived - frames.consumed : 0;
    }

    /** A grab may read only after the GL thread drew the requested preview into its texture. */
    boolean canRead(CameraPreview current, CameraPreview drawn) {
        return current == this && drawn == this;
    }
}
