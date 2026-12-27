package android.graphics;

import android.os.Handler;

public class SurfaceTexture {
    public interface OnFrameAvailableListener {
        void onFrameAvailable(SurfaceTexture surfaceTexture);
    }

    private int attachedTex;
    private long timestamp;
    private boolean released;
    private OnFrameAvailableListener listener;

    public SurfaceTexture(boolean singleBufferMode) {}

    public void setOnFrameAvailableListener(OnFrameAvailableListener l, Handler h) {
        this.listener = l;
    }

    public void setOnFrameAvailableListener(OnFrameAvailableListener l) {
        this.listener = l;
    }

    public void attachToGLContext(int texName) {
        this.attachedTex = texName;
    }

    public void updateTexImage() {
        timestamp++;
    }

    public long getTimestamp() {
        return timestamp;
    }

    public void release() {
        released = true;
    }

    public boolean isReleased() {
        return released;
    }

    public int attachedTex() {
        return attachedTex;
    }
}
