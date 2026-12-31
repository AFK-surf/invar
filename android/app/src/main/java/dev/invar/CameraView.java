package dev.invar;

import android.Manifest;
import android.annotation.SuppressLint;
import android.content.Context;
import android.content.pm.PackageManager;
import android.graphics.Bitmap;
import android.graphics.ImageFormat;
import android.graphics.Matrix;
import android.graphics.Rect;
import android.graphics.SurfaceTexture;
import android.hardware.camera2.CameraAccessException;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CaptureFailure;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.params.StreamConfigurationMap;
import android.hardware.display.DisplayManager;
import android.media.Image;
import android.media.ImageReader;
import android.os.Build;
import android.os.Handler;
import android.os.HandlerThread;
import android.util.Size;
import android.view.Display;
import android.view.Surface;

import java.io.ByteArrayOutputStream;
import java.util.Arrays;

/** Camera2 preview for a native view, with a YUV target used only by an explicit luma capture. */
@SuppressWarnings("deprecation")
final class CameraView extends NativeViews.NView {
    static final int KIND = 6;
    static final int SWITCH = 30;
    static final int REQUEST_LUMA = 31;
    static final int ASK_PERMISSION = 0x7103;
    private static final int DENIED = -5;
    private static final int UNAVAILABLE = -6;
    private static MainActivity permissionOwner; // main thread

    final CameraLuma luma = new CameraLuma();
    private boolean wantedFront; // guarded by this, together with state and preview
    private boolean suspended; // main thread, reopen on resume
    private volatile Run run; // owned by main until CameraDevice.onClosed; GL reads its immutable output
    volatile CameraPreview preview; // read by the GL thread

    CameraView(int id, boolean front) {
        super(id, KIND);
        wantedFront = front;
    }

    static void permissionAnswered(MainActivity owner, boolean granted) {
        if (permissionOwner != owner) return;
        permissionOwner = null;
        for (NativeViews.NView view : NativeViews.views.values()) {
            if (!(view instanceof CameraView)) continue;
            CameraView camera = (CameraView) view;
            if (!granted && (camera.state == 0 || camera.suspended)) {
                camera.suspended = false;
                camera.fail(camera.luma.epoch(), DENIED, "permission denied");
            } else if (granted) {
                camera.start();
            }
        }
    }

    static void activityDestroyed(MainActivity owner) {
        if (permissionOwner == owner) permissionOwner = null;
    }

    @Override
    void make(Context context) {
        start();
    }

    void requestLuma(double maxDim) {
        synchronized (this) {
            if (closed || state < 0) return;
            luma.request(maxDim);
        }
        Host.main.post(() -> {
            if (run != null) run.captureLuma();
        });
    }

    void switchFacing(boolean front) {
        synchronized (this) {
            if (closed || wantedFront == front) return;
            wantedFront = front;
            invalidate(0); // the app also clears its pending request on a switch
        }
        Host.main.post(() -> {
            if (!closed && !Host.resumed) suspend();
            start();
        });
        stood();
        Host.requestFrame();
    }

    /** Called before the paused app can take an old frame, even if a Camera2 callback is already queued. */
    void suspend() {
        synchronized (this) {
            if (closed || state < 0) return;
            suspended = true;
            invalidate(UNAVAILABLE);
        }
        tellLost();
        stopRun();
    }

    void resume() {
        synchronized (this) {
            if (suspended) {
                suspended = false;
                state = 0;
            }
        }
        start();
    }

    void closeLuma() {
        synchronized (this) {
            invalidate(UNAVAILABLE);
        }
    }

    @Override
    void destroy() {
        stopRun();
    }

    NativeViews.Picture.CameraSurface previewSurface() {
        Run current = run;
        return current == null ? null : current.output;
    }

    void previewContextLost(NativeViews.Picture.CameraSurface old) {
        if (old == null || old != previewSurface()) return;
        synchronized (this) {
            if (closed || state < 0) return;
            invalidate(0);
        }
        tellLost();
        stopRun();
    }

    @Override
    void stood() {
        // An unchanged view can have a new Y8 frame. Deliver a wake independently of status deduplication.
        Native.tell(Native.OUTSIDE_STOOD, id, 0);
    }

    private void tellLost() {
        // A quick pause/resume can finish before the app next reads view info. Report loss as its own event.
        Native.tell(Native.OUTSIDE_STOOD, id, -1);
    }

    synchronized int cameraInfo(double[] out) {
        CameraPreview p = preview;
        out[3] = p == null ? 0 : p.width;
        out[4] = p == null ? 0 : p.height;
        out[6] = state == 1 ? 1 : 0;
        out[7] = p == null ? 0 : p.front ? 1 : -1;
        return state;
    }

    /** Called under this monitor. Hardware is stopped on the main thread. */
    private void invalidate(int nextState) {
        luma.reset();
        preview = null;
        state = nextState;
    }

    private void stopRun() {
        if (run != null) run.stop();
        Host.requestFrame();
    }

    private void fail(int epoch, int status, String reason) {
        synchronized (this) {
            if (closed || epoch != luma.epoch()) return;
            invalidate(status);
        }
        tellLost();
        stopRun();
        Host.log("view " + id + ": camera " + reason);
        tell(status);
    }

    @SuppressLint("MissingPermission")
    private void start() {
        final int epoch;
        final boolean front;
        synchronized (this) {
            if (closed || !Host.resumed || clip == null || state != 0) return;
            epoch = luma.epoch();
            front = wantedFront;
        }
        if (run != null) {
            if (run.epoch != epoch) run.stop();
            return;
        }
        MainActivity activity = Host.activity;
        if (activity == null) return;
        try {
            if (activity.checkSelfPermission(Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) {
                if (permissionOwner == null) {
                    permissionOwner = activity;
                    activity.requestPermissions(new String[] {Manifest.permission.CAMERA}, ASK_PERMISSION);
                }
                return;
            }
            CameraManager manager = activity.getSystemService(CameraManager.class);
            if (manager != null) {
                for (String cameraId : manager.getCameraIdList()) {
                    CameraCharacteristics info = manager.getCameraCharacteristics(cameraId);
                    Integer facing = info.get(CameraCharacteristics.LENS_FACING);
                    if (facing == null || facing != (front
                            ? CameraCharacteristics.LENS_FACING_FRONT : CameraCharacteristics.LENS_FACING_BACK)) continue;
                    Run selected = new Run(epoch, activity, info, front);
                    run = selected;
                    try {
                        manager.openCamera(cameraId, selected, Host.main);
                    } catch (CameraAccessException | RuntimeException e) {
                        run = null;
                        picture.retireCameraSurface(selected.output);
                        throw e;
                    }
                    return;
                }
            }
            fail(epoch, UNAVAILABLE, "has no matching lens");
        } catch (SecurityException e) {
            if (permissionOwner == activity) permissionOwner = null;
            fail(epoch, DENIED, "permission unavailable");
        } catch (CameraAccessException | RuntimeException e) {
            if (permissionOwner == activity) permissionOwner = null;
            fail(epoch, UNAVAILABLE, e.toString());
        }
    }

    /** Called on main before the Picture requests a draw for an active camera buffer. */
    boolean previewArrived(NativeViews.Picture.CameraSurface output) {
        Run current = run;
        if (current == null || current.output != output || current.session == null) return false;
        boolean first;
        synchronized (this) {
            if (!current.active()) return false;
            output.frames.arrive();
            first = state == 0;
            if (first) state = 1;
        }
        if (first) {
            tellOnce(1);
            stood();
        }
        return true;
    }

    @Override
    void control(int op, double ignored) {
        if (op == 23) {
            cancelGrab();
        } else if (op == 21) {
            int gen = grab.begin();
            CameraPreview p = preview;
            if (state != 1 || p == null || Host.view == null) {
                commitGrab(gen, null, null);
                return;
            }
            MBView.toRender(() -> {
                if (!grab.isCurrent(gen)) {
                    finishGrab(gen, null, null);
                    return;
                }
                Bitmap frame = null;
                try {
                    frame = picture.readPreview(p);
                    if (frame != null) {
                        Bitmap captured = frame;
                        new Thread(() -> encodeGrab(gen, captured, p.front), "invar-camera-grab").start();
                        return;
                    }
                } catch (RuntimeException e) {
                    Host.log("view " + id + ": camera grab: " + e);
                }
                if (frame != null) frame.recycle();
                finishGrab(gen, null, null);
            });
        }
    }

    private void encodeGrab(int gen, Bitmap frame, boolean mirror) {
        Bitmap shown = frame;
        byte[] data = null;
        try {
            if (mirror) {
                Matrix flip = new Matrix();
                flip.setScale(-1, 1);
                shown = Bitmap.createBitmap(frame, 0, 0, frame.getWidth(), frame.getHeight(), flip, false);
            }
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            if (shown.compress(Bitmap.CompressFormat.PNG, 100, out)) data = out.toByteArray();
        } catch (RuntimeException e) {
            Host.log("view " + id + ": camera grab: " + e);
        } finally {
            if (shown != frame) shown.recycle();
            frame.recycle();
            finishGrab(gen, data, null);
        }
    }

    private static Size streamSize(Size[] sizes, int longLimit, int shortLimit) {
        if (sizes == null || sizes.length == 0) throw new IllegalArgumentException("camera has no output sizes");
        Size smallest = sizes[0], best = null;
        for (Size size : sizes) {
            int w = size.getWidth(), h = size.getHeight();
            if ((long) w * h < (long) smallest.getWidth() * smallest.getHeight()) smallest = size;
            if (Math.max(w, h) <= longLimit && Math.min(w, h) <= shortLimit
                    && (best == null || (long) w * h > (long) best.getWidth() * best.getHeight())) best = size;
        }
        return best == null ? smallest : best;
    }

    /** Owns the camera outputs for one opening. Camera2 state callbacks run on main; the reader has its own queue. */
    private final class Run extends CameraDevice.StateCallback implements DisplayManager.DisplayListener {
        final int epoch, sensor;
        final boolean front;
        final NativeViews.Picture.CameraSurface output;
        final Display display;
        final DisplayManager displays;
        final Size previewSize, lumaSize;
        final boolean rotateAndCrop;
        volatile int rotation;
        CameraDevice device;
        CameraCaptureSession session;
        CaptureRequest lumaCapture;
        HandlerThread readerThread;
        Handler readerHandler;
        ImageReader reader;
        boolean listening, stopped, inFlight;
        final Runnable lumaFinished = () -> {
            inFlight = false;
            captureLuma();
        };

        Run(int epoch, MainActivity activity, CameraCharacteristics info, boolean front) {
            this.epoch = epoch;
            this.front = front;
            display = activity.getWindowManager().getDefaultDisplay();
            displays = activity.getSystemService(DisplayManager.class);
            Integer orientation = info.get(CameraCharacteristics.SENSOR_ORIENTATION);
            sensor = orientation == null ? 0 : orientation;
            int[] cropModes = Build.VERSION.SDK_INT >= 31
                    ? info.get(CameraCharacteristics.SCALER_AVAILABLE_ROTATE_AND_CROP_MODES) : null;
            boolean canDisableCrop = false;
            if (cropModes != null) {
                for (int mode : cropModes) {
                    if (mode == CaptureRequest.SCALER_ROTATE_AND_CROP_NONE) canDisableCrop = true;
                }
            }
            rotateAndCrop = canDisableCrop;

            android.graphics.Point size = new android.graphics.Point();
            display.getRealSize(size);
            int longLimit = Math.min(1920, Math.max(size.x, size.y));
            int shortLimit = Math.min(1080, Math.min(size.x, size.y));
            StreamConfigurationMap streams = info.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
            if (streams == null) throw new IllegalArgumentException("camera has no stream configuration");
            previewSize = streamSize(streams.getOutputSizes(SurfaceTexture.class), longLimit, shortLimit);
            Size[] yuv = streams.getOutputSizes(ImageFormat.YUV_420_888);
            lumaSize = yuv != null && Arrays.asList(yuv).contains(previewSize)
                    ? previewSize : streamSize(yuv, longLimit, shortLimit);
            output = picture.makeCameraSurface();
        }

        boolean active() {
            return !stopped && !closed && epoch == luma.epoch();
        }

        @Override
        public void onOpened(CameraDevice camera) {
            device = camera;
            if (!active()) {
                camera.close();
                return;
            }
            try {
                output.texture.setDefaultBufferSize(previewSize.getWidth(), previewSize.getHeight());
                Surface surface = output.surface;
                reader = ImageReader.newInstance(lumaSize.getWidth(), lumaSize.getHeight(), ImageFormat.YUV_420_888, 2);
                readerThread = new HandlerThread("invar-camera-luma");
                readerThread.start();
                readerHandler = new Handler(readerThread.getLooper());
                reader.setOnImageAvailableListener(this::imageAvailable, readerHandler);
                if (displays != null) {
                    displays.registerDisplayListener(this, Host.main);
                    listening = true;
                }
                Surface yuv = reader.getSurface();
                camera.createCaptureSession(Arrays.asList(surface, yuv), new CameraCaptureSession.StateCallback() {
                    @Override
                    public void onConfigured(CameraCaptureSession configured) {
                        if (!active()) {
                            configured.close();
                            return;
                        }
                        session = configured;
                        try {
                            CaptureRequest.Builder request = camera.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW);
                            request.addTarget(surface);
                            if (rotateAndCrop) request.set(CaptureRequest.SCALER_ROTATE_AND_CROP,
                                    CaptureRequest.SCALER_ROTATE_AND_CROP_NONE);
                            configured.setRepeatingRequest(request.build(), null, Host.main);
                            request.addTarget(yuv);
                            lumaCapture = request.build();
                            updateRotation();
                            captureLuma();
                        } catch (CameraAccessException | RuntimeException e) {
                            failed(e.toString());
                        }
                    }

                    @Override
                    public void onClosed(CameraCaptureSession configured) {
                        if (session == configured) failed("capture session closed");
                    }

                    @Override
                    public void onConfigureFailed(CameraCaptureSession configured) {
                        configured.close();
                        failed("could not configure preview and luma outputs");
                    }
                }, Host.main);
            } catch (CameraAccessException | RuntimeException e) {
                failed(e.toString());
            }
        }

        void captureLuma() {
            if (lumaCapture == null || inFlight || !active() || luma.pending(epoch) == null) return;
            inFlight = true;
            final Surface yuv = reader != null ? reader.getSurface() : null;
            final Handler callbackHandler = readerHandler != null ? readerHandler : Host.main;
            try {
                session.capture(lumaCapture, new CameraCaptureSession.CaptureCallback() {
                    @Override
                    public void onCaptureFailed(CameraCaptureSession session, CaptureRequest request, CaptureFailure failure) {
                        Host.main.post(() -> failed("luma capture failed: " + failure.getReason()));
                    }

                    @Override
                    public void onCaptureSequenceAborted(CameraCaptureSession session, int sequence) {
                        Host.main.post(() -> failed("luma capture aborted"));
                    }

                    @Override
                    public void onCaptureBufferLost(CameraCaptureSession session, CaptureRequest request,
                                                    Surface target, long frameNumber) {
                        if (yuv != null && yuv == target) {
                            Host.main.post(() -> failed("luma buffer lost"));
                        }
                    }
                }, callbackHandler);
            } catch (CameraAccessException | RuntimeException e) {
                failed(e.toString());
            }
        }

        private void imageAvailable(ImageReader source) {
            try {
                Image image = source.acquireLatestImage();
                if (image == null) return;
                try {
                    CameraLuma.Request request = luma.pending(epoch);
                    if (request == null) return;
                    Rect crop = image.getCropRect();
                    Image.Plane plane = image.getPlanes()[0];
                    CameraLuma.Frame frame = CameraLuma.copy(plane.getBuffer(), plane.getRowStride(),
                            plane.getPixelStride(), crop.left, crop.top, crop.width(), crop.height(), rotation, request.maxDim);
                    if (frame == null) {
                        Host.main.post(() -> failed("invalid Y plane layout"));
                    } else if (luma.publish(epoch, request, frame)) {
                        stood();
                    }
                } finally {
                    image.close();
                    Host.main.post(lumaFinished);
                }
            } catch (RuntimeException e) {
                Host.main.post(() -> failed(e.toString()));
            }
        }

        private void updateRotation() {
            synchronized (CameraView.this) {
                if (!active()) return;
                int next = CameraLuma.rotation(sensor, display.getRotation() * 90, front);
                if (preview != null && rotation == next) return;
                rotation = next;
                preview = new CameraPreview(previewSize.getWidth(), previewSize.getHeight(), rotation, front, output.frames);
            }
            stood();
        }

        @Override public void onDisplayAdded(int id) {}
        @Override public void onDisplayRemoved(int id) {}
        @Override public void onDisplayChanged(int id) {
            if (id == display.getDisplayId() && session != null) updateRotation();
        }

        @Override
        public void onDisconnected(CameraDevice camera) {
            cameraLost(camera, "disconnected");
        }

        @Override
        public void onError(CameraDevice camera, int error) {
            cameraLost(camera, "device error " + error);
        }

        private void cameraLost(CameraDevice camera, String reason) {
            device = camera;
            if (active()) failed(reason);
            else camera.close();
        }

        @Override
        public void onClosed(CameraDevice camera) {
            stop();
            if (run == this) {
                run = null;
                picture.retireCameraSurface(output);
                start();
            }
        }

        private void failed(String reason) {
            if (active()) fail(epoch, UNAVAILABLE, reason);
        }

        void stop() {
            if (stopped) return;
            stopped = true;
            if (listening) displays.unregisterDisplayListener(this);
            if (session != null) session.close();
            if (device != null) device.close();
            if (reader != null) {
                ImageReader oldReader = reader;
                reader = null;
                oldReader.setOnImageAvailableListener(null, null);
                // Close after any listener already reading a plane from this reader.
                if (readerHandler != null) readerHandler.post(oldReader::close);
                else oldReader.close();
            }
            if (readerThread != null) readerThread.quitSafely();
        }
    }
}
