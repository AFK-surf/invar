package dev.invar;

import android.content.Context;
import android.opengl.GLSurfaceView;
import android.os.Looper;
import android.icu.text.BreakIterator;
import android.text.Editable;
import android.text.InputType;
import android.text.Selection;
import android.text.Spanned;
import android.text.TextWatcher;
import android.view.Choreographer;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.ViewTreeObserver;
import android.view.inputmethod.BaseInputConnection;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.ExtractedText;
import android.view.inputmethod.ExtractedTextRequest;
import android.view.inputmethod.InputConnection;
import android.view.inputmethod.InputMethodManager;

import java.util.ArrayDeque;

import javax.microedition.khronos.egl.EGLConfig;
import javax.microedition.khronos.opengles.GL10;

/**
 * The surface the app (Pion, in libinvar_android.so) draws on. The app's frames, input and what it is told
 * run on its own thread (the logic thread, one for the process; a ui::Worker's
 * work on threads of its own); the GL context is the GL thread's, which draws each
 * frame the app made and swaps it. A GPU slowed by its heat, or a display's
 * buffers all taken, holds only the GL thread in eglSwapBuffers: the app goes
 * on taking the touches and laying out the next frame meanwhile, and the GL
 * thread draws the newest it was handed (the frame waiting: android_host.c),
 * never a queue of old ones. What the app asks of the GL context (a picture's
 * texture made, a stream's frame latched) is put on the GL thread's queue
 * (toRender) in its order among the frames: done before the frame handed over
 * after it is drawn, and after the one handed over before it; what lets go of
 * what a frame draws, once a frame handed over after it is on the screen
 * (toRetire). FrameMail keeps what the two threads hand each other. Frames are
 * paced by the display's vsync (Choreographer), one per vsync at most, each
 * told that vsync's time, as Compose's frames are: a frame asked for while
 * touches are handled (the input phase of a vsync) is made at that vsync, one
 * asked for by a frame (an animation) at the next; the system's back, said in
 * a vsync's animation phase, is made by the next (back()). A run to a declared
 * moment (Host.shotAt) and an offscreen render's (INVAR_DL) make and draw each frame on
 * the GL thread, as one did before (ONE).
 */
public class MBView extends GLSurfaceView implements GLSurfaceView.Renderer {
    private static boolean started;  // the app's main runs once per process
    /**
     * Whose GL context the host's drawing (its programs, textures, atlas: android_host.c) was last set up in: a count,
     * each view's own set when it set it up. Two views (MainActivity's and an OverActivity's) each have a context of
     * their own; one drawn after the other set it up in its own sets it up again in its own first.
     */
    private static volatile int setUp;
    private volatile int mine;
    /** The drawing (its view's {@code mine}) that last drew on a surface (GL threads): FrameMail.mayQuiet. */
    private static volatile int drawnBy;
    /** Latest display density (main thread writes it). */
    volatile float density;
    /** Height in pixels, published by the main thread for native page placement. */
    volatile int layoutHeight;
    /** Screen density sampled by the app thread for the frame it is building. */
    static volatile float appDensity = 1f;
    /** View generation assigned by Host.attachView (guards queued input across view switches). */
    volatile int viewGen;

    /**
     * The app made and drawn on the GL thread alone, as before there were two (a run to a declared moment: its frames
     * on a clock of their own, each drawn as it is made; an offscreen render's, whose app's main holds that thread while it
     * draws): decided as the first view is made, once the activity has taken its hooks (MainActivity).
     */
    static boolean ONE;

    /** The app's thread (null with ONE): the app's frames, input and what it is told run here, one at a time. */
    private static final LogicThreadGate<android.os.Handler> logicGate = new LogicThreadGate<>();
    private static android.os.HandlerThread logicThread;
    private static volatile android.os.Handler logic;
    private static int logicTid;

    /** Creates the single process-wide {@code invar-logic} thread (invoked at most once under {@link #logicGate}). */
    private static android.os.Handler createLogic() {
        logicThread = new android.os.HandlerThread("invar-logic", android.os.Process.THREAD_PRIORITY_URGENT_DISPLAY);
        logicThread.start();
        android.os.Handler h = new android.os.Handler(logicThread.getLooper());
        logic = h;
        h.post(() -> logicTid = android.os.Process.myTid());
        return h;
    }

    /**
     * Runs {@code task} on the app's single {@code invar-logic} thread (starting it if no view has opened yet).
     * Executes inline synchronously when already on {@code invar-logic}; ignores {@code null} or single-thread
     * {@code ONE} mode.
     */
    static void runOnLogic(Runnable task) {
        logicGate.run(task, MBView::createLogic,
                h -> android.os.Looper.myLooper() == h.getLooper(),
                h -> h.post(task));
    }

    public MBView(Context c) {
        super(c);
        density = DisplayDensity.updated(1f, c.getResources().getDisplayMetrics().density);
        ONE = logicGate.decideMode(Host.shotAt >= 0 || Env.get("INVAR_DL") != null, MBView::createLogic);
        setEGLContextClientVersion(3);
        setEGLConfigChooser(8, 8, 8, 8, 0, 0);
        // On top of the window, translucent: the app over another app (OverActivity) draws over that app, nothing of
        // its own ground; native views (NativeViews: a player, a page) are drawn in it, by their pictures.
        getHolder().setFormat(android.graphics.PixelFormat.TRANSLUCENT);
        setZOrderOnTop(true);
        setPreserveEGLContextOnPause(true);
        setRenderer(this);
        setRenderMode(RENDERMODE_WHEN_DIRTY);
        setFocusable(true);
        setFocusableInTouchMode(true);
    }

    /** Refresh the view's density on the main thread. The next app frame applies it to text and native views. */
    boolean updateDensity(float next) {
        float d = DisplayDensity.updated(density, next);
        if (d == density) return false;
        density = d;
        fresh.accumulateAndGet(100, Math::max);
        wantFrame();
        return true;
    }

    @Override
    protected void onSizeChanged(int w, int h, int oldw, int oldh) {
        super.onSizeChanged(w, h, oldw, oldh);
        layoutHeight = h;
    }

    /** The app's widgets for Android's accessibility (A11y): made as the app first tells them. */
    private A11y a11y;

    A11y a11y() {
        if (a11y == null) a11y = new A11y(this);
        return a11y;
    }

    @Override
    public android.view.accessibility.AccessibilityNodeProvider getAccessibilityNodeProvider() {
        if (!A11y.isScreenReaderOn()) return null;
        return a11y != null && a11y.any() ? a11y : super.getAccessibilityNodeProvider();
    }

    @Override
    protected boolean dispatchHoverEvent(android.view.MotionEvent e) {
        // a finger exploring the screen with a screen reader on: the widget under it (A11y)
        if (A11y.isScreenReaderOn() && a11y != null && a11y.any() && a11y.hover(e)) return true;
        return super.dispatchHoverEvent(e);
    }

    /** A login form of a site the app asks the autofill service for, while it does (Autofills); none else. */
    @Override
    public void onProvideAutofillVirtualStructure(android.view.ViewStructure structure, int flags) {
        Autofills.provide(this, structure);
    }

    /** The login the autofill service filled into that form (Autofills). */
    @Override
    public void autofill(android.util.SparseArray<android.view.autofill.AutofillValue> values) {
        Autofills.filled(values);
    }

    // ---- its surface (main thread) ----

    /** Whether its GL thread draws: its surface there and the view not paused (onStop to onResume). */
    private volatile boolean glAlive, paused;

    /** Its surface made: the streams' layers (StreamLayer) put under it, where it is the host's. */
    @Override
    public void surfaceCreated(android.view.SurfaceHolder holder) {
        mail.resumeWait();
        setPreserveEGLContextOnPause(true);
        pacer.resetContinuity(System.nanoTime());
        presentResetAsked = true;
        super.surfaceCreated(holder);
        if (Host.view == this) StreamLayer.parentFrom(this);
    }

    /** Its surface gone: the streams' layers off the screen with it (kept, to be put under the next). */
    @Override
    public void surfaceDestroyed(android.view.SurfaceHolder holder) {
        glAlive = false;
        glSettling = false;
        stopDrive(false);
        // Wake any GL thread blocked in mail.awaitFresh() and any logic thread blocked in glSync() BEFORE
        // super.surfaceDestroyed(holder) synchronously waits for GLThread, preventing main-thread pause stalls.
        // Queue trim() ahead of super.surfaceDestroyed(holder): GLSurfaceView's GLThread drains its event queue
        // before detaching the EGL surface, freeing transient VRAM while the EGL context is still current.
        mail.cancelWait();
        abortGlSync();
        trim();
        Native.surfaceGone();
        pacer.resetContinuity(0L);
        presentResetAsked = true;
        postToApp(pacer::surfaceReset);
        StreamLayer.parentGone(this);
        super.surfaceDestroyed(holder);
    }

    /** Its drawing paused (MainActivity's onStop): the app makes no frame for it till it is resumed. */
    @Override
    public void onPause() {
        paused = true;
        glSettling = false;
        lastSettleNs = 0L;
        stopDrive(false);
        mail.cancelWait();
        abortGlSync();
        if (settleScheduled.getAndSet(false)) {
            Host.main.post(() -> Choreographer.getInstance().removeFrameCallback(settleVsync));
        }
        uploadDrainScheduled.set(false);
        if (uploadVsyncScheduled.getAndSet(false)) {
            Host.main.post(() -> Choreographer.getInstance().removeFrameCallback(uploadVsync));
        }
        pacer.setImeMoving(false);
        pacer.resetContinuity(0L);
        presentResetAsked = true;
        // queued before the GL thread pauses (it takes its queue first): its context still current there if surface alive
        trim();
        if (!ONE && logic != null) {
            logic.post(this::closeHints);
        } else {
            queueEvent(this::closeHints);
        }
        super.onPause();
    }

    /** Its drawing resumed: ADPF session recreated before the first frame so PowerHAL raises uclamp promptly. */
    @Override
    public void onResume() {
        solidWake.resume(viewGen);
        mail.resumeWait();
        mail.takeDropped();
        setPreserveEGLContextOnPause(true);
        if (ONE) {
            pacer.resetContinuity(System.nanoTime());
            super.onResume();
            paused = false;
        } else {
            super.onResume();
            pacer.resetContinuity(System.nanoTime());
            paused = false;
        }
        glWorked.set(0L);
        postToApp(() -> {
            if (paused) return;
            adpf.beginResumeBoost();
            wakeHints();
        });
        if (!ONE && !imageUploads.isEmpty()) {
            requestUploadDrain();
        }
        if (!ONE && mail.pending()) {
            requestRender();
        }
        wantFrame();
    }

    /** Deferred trim requested while no GL context was current (e.g. after surfaceDestroyed before onStop). */
    private volatile boolean trimPending;

    /**
     * What drawing holds beyond its frames given back on the GL thread (android_host.c's mb_render_trim: glass's
     * textures, the canvas and read back's framebuffers), made again as a frame needs them. If the surface was already
     * destroyed and no context is current yet, trimPending runs Native.trim() as soon as the preserved context is
     * current again on wakeup (onSurfaceChanged / drawOnGl).
     */
    void trim() {
        glSettling = false;
        trimPending = true;
        queueEvent(() -> {
            if (glCurrent()) {
                trimPending = false;
                Native.trim();
            }
        });
    }

    /**
     * Foreground critical memory pressure ({@code TRIM_MEMORY_RUNNING_CRITICAL}): trims transient GL caches now and
     * disables EGL context preservation for the next {@code onPause()} cycle (GLThread reads this flag on pause).
     */
    void trimOnCriticalMemory() {
        setPreserveEGLContextOnPause(false);
        trim();
    }

    // ---- the app's thread ----

    /** {@code r} run on this view's drawing thread (logic thread when !ONE, else this view's GL thread). */
    private void postToApp(Runnable r) {
        if (!ONE && logic != null) logic.post(r);
        else queueEvent(r);
    }

    /** {@code r} run on the app's thread, after what is there now: the GL thread's with ONE. */
    static void onApp(Runnable r) {
        if (logic != null) {
            logic.post(r);
            return;
        }
        MBView v = Host.view;
        if (v != null) v.queueEvent(r);
    }

    /** Runs r on the app's thread and asks for a frame. */
    void toApp(Runnable r) {
        onApp(r);
        wantFrame();
    }

    // ---- the GL thread's queue: what the app asks of the GL context, in its order among the frames ----

    /** The frame waiting, the GL thread's queue and what is let go once no frame on the screen uses it (FrameMail). */
    private static final FrameMail<MBText.Placed> mail = new FrameMail<>(new FrameMail.Frames<MBText.Placed>() {
        @Override public boolean publish() { return Native.publish(); }

        @Override public boolean lastPublishedHad3d() { return Native.lastPublishedHad3d(); }

        @Override public boolean quiet() {
            return Native.quiet() && !Latency.running() && !MBText.frameAsked() && Host.shotAt < 0;
        }

        @Override public void dropMade() { Native.dropMade(); }

        @Override public boolean take(boolean shown) { return Native.take(shown); }

        @Override public void dropPending() { Native.dropPending(); }

        @Override public int built() { return Latency.frameBuilt(); }

        @Override public void merged(int from, int to) { Latency.merged(from, to); }

        @Override public String frameName() { return MBText.takeFrameName(); }

        @Override public void dropped(java.util.List<MBText.Placed> glyphs) {
            for (MBText.Placed g : glyphs) g.release();
        }

        @Override public void failed(RuntimeException e) {
            Host.log("gl: " + e);
            android.util.Log.e("invar", "gl task", e);
        }
    });

    private static final long IMAGE_UPLOAD_BUDGET_NS = 2_000_000L;
    private static final int IMAGE_UPLOAD_MAX_PER_FRAME = 2;
    private static final ImageUploadQueue imageUploads = new ImageUploadQueue();

    private static void logGlTaskError(RuntimeException e) {
        Host.log("gl: " + e);
        android.util.Log.e("invar", "gl task", e);
    }

    /**
     * Enqueues a decoded image texture upload for budgeted execution on the GL thread (after {@code eglSwapBuffers}
     * during active animation, or immediately when idle). With ONE, queues directly on the GL thread.
     */
    static void enqueueImageUpload(Runnable r) {
        MBView v = Host.view;
        if (ONE) {
            if (v != null) v.queueEvent(r);
            return;
        }
        imageUploads.enqueue(r);
        if (v != null) v.requestUploadDrain();
    }

    private final java.util.concurrent.atomic.AtomicBoolean uploadDrainScheduled = new java.util.concurrent.atomic.AtomicBoolean();
    private final java.util.concurrent.atomic.AtomicBoolean uploadVsyncScheduled = new java.util.concurrent.atomic.AtomicBoolean();
    private final Choreographer.FrameCallback uploadVsync = this::onUploadVsync;
    // GL-thread-only timestamps used to keep image uploads strictly post-swap during active animation
    // and paced to <= 1 budgeted slice per vsync while idle.
    private long lastSwapNs;
    private long lastUploadNs;

    private void requestUploadDrain() {
        if (!paused && uploadDrainScheduled.compareAndSet(false, true)) {
            queueEvent(this::glUploadsDue);
        }
    }

    private void glUploadsDue() {
        uploadDrainScheduled.set(false);
        if (paused || swapPending || !glCurrent() || imageUploads.isEmpty()) return;
        // If an app frame is already waiting to draw, finishSwap() will drain the single post-swap slice.
        if (mail.pending()) return;
        long now = System.nanoTime();
        if (ImageUploadQueue.shouldDeferPreDraw(now, lastSwapNs, lastUploadNs, false)) {
            // Active animation (swap within ACTIVE_SWAP_WINDOW_NS) or recent idle slice: do not run
            // texImage2D on the pre-draw critical path; keep a vsync fallback armed in case animation ends.
            scheduleImageUploadNextVsync();
            return;
        }
        drainImageUploads();
    }

    private void drainImageUploads() {
        if (imageUploads.isEmpty()) return;
        boolean more = imageUploads.drainBudget(
                IMAGE_UPLOAD_BUDGET_NS, IMAGE_UPLOAD_MAX_PER_FRAME, System::nanoTime, MBView::logGlTaskError);
        lastUploadNs = System.nanoTime();
        if (more) scheduleImageUploadNextVsync();
    }

    private void scheduleImageUploadNextVsync() {
        if (paused || Host.view != this) return;
        if (uploadVsyncScheduled.compareAndSet(false, true)) {
            Host.main.post(() -> {
                if (paused || Host.view != this || imageUploads.isEmpty()) {
                    uploadVsyncScheduled.set(false);
                    return;
                }
                Choreographer.getInstance().postFrameCallback(uploadVsync);
            });
        }
    }

    private void onUploadVsync(long t) {
        uploadVsyncScheduled.set(false);
        if (paused || Host.view != this || imageUploads.isEmpty()) return;
        requestUploadDrain();
    }

    /**
     * {@code r} run on the GL thread (its context current): after the frames handed over before it are drawn, before
     * those handed over after it (from the app's thread: a texture made; a stream's frame latched for the frame that
     * shows it); from another thread (a picture decoded), as soon as it can. With ONE, the GL thread's queue as it was.
     */
    static void toRender(Runnable r) {
        MBView v = Host.view;
        if (ONE) {
            if (v != null) v.queueEvent(r);
            return;
        }
        mail.task(r);
        if (v != null) v.queueEvent(MBView::glTasksDue);
    }

    /**
     * {@code r}, which makes a texture the frame being made draws, done on the GL thread before that frame is drawn (the
     * app's thread: FrameMail.texture). With ONE, at once: the app's frame is the GL thread's, its context current, and what is
     * queued there runs only after the frame.
     */
    static void beforeNextFrame(Runnable r) {
        MBView v = Host.view;
        if (ONE) {
            if (glCurrent()) r.run();
            else if (v != null) v.queueEvent(r);
            return;
        }
        mail.texture(r);
        if (v != null) v.queueEvent(MBView::glTasksDue);
    }

    /**
     * The glyphs put since the last frame handed over, handed to the GL thread with no frame after them (an atlas's
     * pages given back as the app rests: MBText.atlasPages), in order with what was handed over before. With ONE, put in
     * at once: the app's frame is the GL thread's, its context current.
     */
    static void glyphsOnly() {
        if (ONE) {
            MBText.flush(false);
            return;
        }
        MBView v = Host.view;
        if (mail.glyphsOnly(MBText.placed) && v != null) v.requestRender();
    }

    /**
     * {@code r}, which lets go of what a frame draws (a picture's texture, a native view's, a stream's), run on the GL
     * thread once a frame the app's thread hands over after it is drawn on the screen: the frame kept till then is
     * drawn again as a native view's picture changes or the surface asks, and still draws it (FrameMail.retire). With
     * ONE, after the frame being made, which is drawn as it is made.
     */
    static void toRetire(Runnable r) {
        if (ONE) {
            MBView v = Host.view;
            if (v != null) v.queueEvent(r);
            return;
        }
        mail.retire(r);
    }

    /**
     * The tasks of the GL thread's queue that may run now: all those before the frame pending (all of them, none). Not
     * while its context is not current (the view paused: its events still run, its surface let go): the next frame
     * drawn does them, where the app's thread made them while it was (a stream's frame latched on a SurfaceTexture of
     * a context not current fails).
     */
    private static void glTasksDue() {
        if (!glCurrent()) return;
        mail.runTasks(mail.pendingSeqNow());
    }

    /** Whether a GL context is current on this thread. */
    private static boolean glCurrent() {
        return android.opengl.EGL14.eglGetCurrentContext() != android.opengl.EGL14.EGL_NO_CONTEXT;
    }

    // ---- GL thread ----

    @Override
    public void onSurfaceCreated(GL10 gl, EGLConfig config) {
        drawingThread();
        java.io.File cacheDir = getContext().getCacheDir();
        if (cacheDir != null) {
            Native.setShaderCacheDir(new java.io.File(cacheDir, "invar_gl_cache").getAbsolutePath());
        }
        boolean lost = Native.surfaceCreated();
        trimPending = false;
        NativeViews.textureMostReset();
        NativeViews.textureMostRead();
        mine = ++setUp;
        refreshDrawingThreads(false);
        swapPending = false;
        presentReset();
        mail.takeDropped();
        lastSwapNs = 0L;
        lastUploadNs = 0L;
        if (ONE) {
            systemFrameNeeded = true;
            mail.contextTold(mail.contextMade());
            MBText.reset();
            if (lost) Native.imagesUntold();
            if (!started) {
                started = true;
                // (a run to a declared moment: the app's clock is its frames' from the start, shotFrame below)
                if (Host.shotAt >= 0) Native.ownClock();
                appDensity = density;
                Native.start();
            }
            return;
        }
        contextMade(lost);
        if (!started) {
            started = true;
            Native.twoThreads();
            logic.post(() -> {
                MBView active = Host.view;
                appDensity = active != null ? active.density : density;
                Native.start();
            });
        }
        // (the first frame the app makes, waited for a while before the surface is shown without one: frameFirst)
        fresh.set(1000);
    }

    /**
     * Drawing set up in a context made anew (GL thread): what the app's thread keeps of what was in the old one let go
     * there (the glyphs' places in the atlases, MBText.reset; the images' textures, to be told again as each is
     * uploaded anew: Native.imagesUntold, then decoded again), and a frame of the app's made, drawn whole. No frame
     * made before the app's thread let go of the old atlas is drawn in the new context (FrameMail.contextMade).
     */
    private void contextMade(boolean lost) {
        // (the frame waiting let go: its glyphs are in the old atlas; so are those of any the app hands over till it is
        // told, FrameMail)
        long gen = mail.contextMade();
        long cgen = Native.glCtxGen();
        logic.post(() -> {
            MBText.reset();
            if (lost) {
                Native.imagesUntold();
                // (decoded again after the told are cleared: an upload's telling can only come after, on this thread)
                Images.reload();
            }
            Native.appCtxGen(cgen);
            mail.contextTold(gen);
            pacer.appWanted.set(true);
            wantFrame();
        });
    }

    @Override
    public void onSurfaceChanged(GL10 gl, int w, int h) {
        // a surface again, its context kept from before it went (setPreserveEGLContextOnPause: onSurfaceCreated is not
        // told again as the app comes back from the background), so the GL thread draws again from here
        boolean wasAlive = glAlive;
        refreshDrawingThreads(wasAlive);
        if (!wasAlive || trimPending) {
            trimPending = false;
            Native.trim();
        }
        if (!wasAlive) {
            swapPending = false;
            mail.takeDropped();
            pacer.resetContinuity(System.nanoTime());
            presentReset();
        }
        Native.resize(w, h);
        long stoppedGen = driveScheduler.stop();
        cancelDriveVsync(stoppedGen);
        // (a new surface, told after it is made, or the same at another size: whatever was said of the rate, nothing said)
        if (ONE) {
            systemFrameNeeded = true;
            pacer.sayRate(false);
            return;
        }
        postToApp(() -> pacer.sayRate(false));
        // (the frame of the new size waited for a while: the one the surface shows next is the app's at that size)
        fresh.accumulateAndGet(100, Math::max);
        wantFrame();
    }

    /**
     * How long the next frame drawn waits for one the app makes (ms; 0: none): the first a surface shows, and one at a
     * new size, are the app's made for it, not the frame kept (none yet, or at the old size) drawn again. A while at
     * most: the app's thread may be busy (a long first frame).
     */
    private final java.util.concurrent.atomic.AtomicInteger fresh = new java.util.concurrent.atomic.AtomicInteger();

    /** GL adaptive glass settling state (written on GL thread, read on drawing thread via nonPacedActive). */
    private volatile boolean glSettling;
    /** Timestamp (ns) of the last native-view picture redraw (read on drawing thread via nonPacedActive). */
    private volatile long lastPictureRedrawNs;
    /** Coalesces paced-rate lift posts from GL/main threads to the drawing thread. */
    private final java.util.concurrent.atomic.AtomicBoolean liftPending = new java.util.concurrent.atomic.AtomicBoolean();

    private void notePictureActivity() {
        lastPictureRedrawNs = System.nanoTime();
        if (pacer.isPacedActive() && liftPending.compareAndSet(false, true)) {
            postToApp(() -> {
                liftPending.set(false);
                pacer.recheckRate();
            });
        }
    }

    /** Which vsync the next frame is made for, and the rate the surface says of the display (FramePacer). */
    private final FramePacer pacer = new FramePacer(new FramePacer.Platform() {
        @Override public long nanoTime() { return System.nanoTime(); }

        @Override public boolean onMain() { return Looper.myLooper() == Looper.getMainLooper(); }

        @Override public void postMain(Runnable r) { Host.main.post(r); }

        @Override public void postVsync() { postVsync(0L); }

        @Override public void postVsync(long gen) { MBView.this.postVsync(gen); }

        @Override public void atNextVsyncOnDrawing(Runnable r) {
            Host.main.post(() -> Choreographer.getInstance().postFrameCallback(t -> postToApp(r)));
        }

        @Override public void requestRender() { makeFrame(); }

        @Override public boolean setRate(float rate) { return surfaceRate(rate); }

        @Override public boolean typing() { return MBView.fieldOpen(); }

        @Override public boolean glSettling() {
            if (!glSettling) return false;
            if (!Native.adaptiveSettling()) {
                glSettling = false;
                return false;
            }
            return true;
        }

        @Override public boolean pictureActive() {
            long pns = lastPictureRedrawNs;
            return pns != 0L && System.nanoTime() - pns < 150_000_000L;
        }
    });

    /** A frame made as soon as the app's thread can (FramePacer's requestRender): drawn on the GL thread with ONE. */
    private final java.util.concurrent.atomic.AtomicBoolean making = new java.util.concurrent.atomic.AtomicBoolean();
    /** ONE-mode marker: set on onSurfaceCreated/onSurfaceChanged so the next onDrawFrame builds an app frame. */
    private volatile boolean systemFrameNeeded;

    private void makeFrame() {
        if (ONE) {
            requestRender();
            return;
        }
        if (making.compareAndSet(false, true)) logic.post(this::frameOnApp);
    }

    // A picture at a declared moment (Host.shotAt, --ei shot_at MS: scripts/shots.sh android): the run's frames are on
    // a clock of their own, 1/60 s a frame from 0, as a stable run's on macOS (mac_app.m) and the browser's
    // (web/host.js shot_at), each drawn at the next vsync whether the app asks for it or not, until that clock reaches
    // MS; that frame drawn, no other ("SHOT n t" on the log: adb's screencap takes it), and a frame the system asks
    // for after it drawn at the same moment. The clock stands still while the app awaits the host (an image decoding:
    // what its last frame said), so the picture is of the app at MS on its own clock, however fast the machine is.
    // Never "once the app is at rest": that is settling by another name (a moment is declared, or a drive waits for the
    // page's own named event). Both on the GL thread (ONE).
    private double shotClock;
    private int shotFrames;
    private volatile boolean shotTaken;

    private void shotFrame(float w, float h, float d) {
        double t = shotClock;
        boolean rescaled = beginFrame(d);
        try {
            takeBacks(Long.MAX_VALUE);
            frame(w, h, d, t, 0, rescaled);
            gpuErrors();
        } finally {
            MBText.flushAhead();
            MBText.endFrame();
        }
        // (a run to a moment: the native views' frames put where they show at once)
        NativeViews.framed(false);
        // Keep the clock at this instant until the replacement frame can actually be shown.
        if (mail.needsAtlasFrame()) return;
        Script.frameDrawn();
        if (shotTaken) return;
        shotFrames++;
        // (the run's way to its moment said every half second of its clock: a machine drawing slowly, the emulator's
        // software renderer on a runner's CPU, is told from one that stopped by these, not by how long it took)
        if (shotFrames % 30 == 0) Host.log("shot: frame " + shotFrames + " at " + t);
        if (Native.awaiting() > 0) {
            // the clock stands still; the host's answer asks for the next frame
            return;
        }
        if (t >= Host.shotAt) {
            shotTaken = true;
            // said once it is on the screen: swapped as this returns, taken by the compositor at the next vsync,
            // shown by the one after
            final String said = "SHOT " + shotFrames + " " + t;
            // (and not before the window is the one shown: the system's starting window, its splash, is over the
            // app's until the app's has drawn and taken the focus, a picture as early as the first frame would be of
            // the splash; and the system fades that out after it, so a picture is taken once its window is gone too:
            // scripts/android.sh shown)
            Runnable say = () -> Choreographer.getInstance().postFrameCallback(a ->
                    Choreographer.getInstance().postFrameCallback(b -> Host.log(said)));
            Host.main.post(() -> {
                if (hasWindowFocus()) {
                    say.run();
                    return;
                }
                // (said, so a picture that never comes is told by what it waits for)
                Host.log("shot: " + said.substring(5) + " waits for the window's focus");
                getViewTreeObserver().addOnWindowFocusChangeListener(new ViewTreeObserver.OnWindowFocusChangeListener() {
                    @Override
                    public void onWindowFocusChanged(boolean focused) {
                        if (!focused) return;
                        getViewTreeObserver().removeOnWindowFocusChangeListener(this);
                        say.run();
                    }
                });
            });
            return;
        }
        shotClock = shotFrames * (1000.0 / 60.0);
        wantFrame();
    }

    // Both drawing modes need an app frame on entry and expiry. Redrawing the kept instances
    // alone cannot switch the app between glass and solid fill.
    private final FramePacer.SolidWake solidWake = new FramePacer.SolidWake() {
        @Override void postDelayed(Runnable wake, long delayMs) {
            Host.main.postDelayed(wake, delayMs);
        }

        @Override int currentContext() { return setUp; }
        @Override int currentGeneration() { return viewGen; }

        @Override void requestIfActive() {
            if (Host.view == MBView.this && glAlive && !paused) wantFrame();
        }
    };

    private void gpuErrors() {
        int flags = Native.takeGpuError();
        if (flags == 0) return;
        solidWake.onError(flags, mine, viewGen);
        if ((flags & 1) != 0) {
            Native.trim();
            Host.log("gl: GL_OUT_OF_MEMORY, trimmed caches and requested solid glass");
        }
        if ((flags & 2) != 0 && (flags & FramePacer.SolidWake.STARTED) != 0)
            Host.log("gl: glass unavailable after retry, requesting solid glass for 15 seconds");
    }

    @Override
    public void onDrawFrame(GL10 gl) {
        // a view not the host's (its activity paused under another of the app's: an OverActivity's draws), kept as it
        // last drew: one thread draws the app at a time
        if (Host.view != this) return;
        if (!ONE) {
            drawOnGl();
            return;
        }
        Latency.frameBegins();
        FramePacer.Taken tk = pacer.takeRender();
        boolean app = tk.app, pictured = tk.pictured;
        boolean sys = systemFrameNeeded;
        systemFrameNeeded = false;
        // another view set the drawing up in its own context since this one did (an OverActivity came and went): set
        // up again here, at this view's size
        if (mine != setUp) {
            Native.surfaceCreated();
            mail.contextTold(mail.contextMade());
            MBText.reset();
            Native.imagesUntold();
            Native.resize(getWidth(), getHeight());
            mine = ++setUp;
            sys = true;
            app = true;
        }
        // the native views' pictures come since the last frame, for this one to draw where it shows them
        NativeViews.latch();
        // the soft keyboard's height off the bottom (Host.imeBottom, as it moves): the app lays out above it, the
        // surface keeps its size (resizing it with each step of the keyboard's motion would be far too slow)
        final float d = density;
        float w = getWidth() / d, h = Math.max(1, getHeight() - Host.imeBottom) / d;
        if (Host.shotAt >= 0) {
            shotFrame(w, h, d);
            return;
        }
        // no app frame or system rebuild needed (picture-only redraw, expose, or already-consumed pacer request):
        // redraw the kept frame so GLSurfaceView's unconditional eglSwapBuffers always presents valid content
        long[] at = tk.vsyncAt;
        if (!app && !sys && d == appDensity) {
            if (mail.needsAtlasFrame()) Native.atlasFallback(false);
            else Native.redraw(0);
            gpuErrors();
            glSettling = !mail.needsAtlasFrame() && Native.adaptiveSettling();
            if (pictured) notePictureActivity();
            showAt(at[1]);
            NativeViews.framed(false);
            if (pictured) pacer.redrawn();
            Latency.frameEnds(Latency.frameBuilt());
            return;
        }
        long began = System.nanoTime();
        FramePacer.Begun b = pacer.begin(at, began, tk.external, tk.continuityGen);
        boolean later;
        boolean more;
        boolean rescaled = beginFrame(d);
        try {
            // the system's back said before this frame's vsync (back(), below); what was said after it, the next frame's
            later = takeBacks(b.vsync != 0 ? b.vsync : began);
            // (what it waits for said again by the frame, if it still does: Host.wakeAfter, from its time)
            pacer.clearWake();
            buildingFor = b.now;
            pacedRate = 0;
            driveScheduler.stop();
            more = frame(w, h, d, b.now, b.late, rescaled);
            buildingFor = -1;
            gpuErrors();
        } finally {
            buildingFor = -1;
            MBText.flushAhead();
            MBText.endFrame();
        }
        glSettling = !mail.needsAtlasFrame() && Native.adaptiveSettling();
        // (a stream's frame shown in it whose view did not move: put on its layer now, StreamLayer.show)
        StreamLayer.frameEnded();
        showAt(b.shows);
        pacer.ended(more, later, b.following, pacedRate, b.externalDemand);
        thermalFrame(more || later || b.following || pacer.touching || pacer.typingNow());
        // (the native views moved in it: their frames follow once they rest)
        NativeViews.framed(more || later);
        Script.frameDrawn();
        frameWorked(System.nanoTime() - began, 0);
        Latency.frameEnds(Latency.frameBuilt());
    }

    /**
     * A frame of the app's made (its thread, as the pacer asks: FramePacer's requestRender), as the GL thread made one
     * with ONE (onDrawFrame above), and handed over to be drawn (handOver); only the last drawn again where only a
     * native view's picture changed. None while its drawing is paused, or it is not the host's: asked for again as it
     * is resumed (onResume).
     */
    private void frameOnApp() {
        making.set(false);
        if (Host.view != this || paused) return;
        if (mail.pauseIf3dBacklogFull()) {
            if (!paused && glAlive) requestRender();
            return;
        }
        FramePacer.Taken tk = pacer.takeRender();
        boolean app = tk.app, pictured = tk.pictured;
        if (!app && !pictured) return;
        Latency.frameBegins();
        final int imeUsed = Host.imeBottom;
        final float d = density;
        float w = getWidth() / d, h = Math.max(1, getHeight() - imeUsed) / d;
        long[] at = tk.vsyncAt;
        if (pictured && !app) {
            boolean pacedBefore = pacer.isPacedActive();
            notePictureActivity();
            pacer.recheckRate();
            boolean pacedExit = pacer.consumePacedExit();
            if (mail.redrawAsked(at[1], pacedBefore || pacedExit || tk.picturedPaced)) requestRender();
            NativeViews.framed(false);
            pacer.redrawn();
            return;
        }
        long began = System.nanoTime();
        FramePacer.Begun b = pacer.begin(at, began, tk.external, tk.continuityGen);
        boolean later;
        boolean more;
        boolean rescaled = beginFrame(d);
        try {
            later = takeBacks(b.vsync != 0 ? b.vsync : began);
            pacer.clearWake();
            buildingFor = b.now;
            pacedRate = 0;
            driveScheduler.stop();
            more = frame(w, h, d, b.now, b.late, rescaled);
            buildingFor = -1;
            boolean driving = Native.driveActive();
            // (a stream's frame shown in it whose view did not move: put on its layer now, StreamLayer.show)
            StreamLayer.frameEnded();
            boolean pacedBefore = pacer.isPacedActive();
            boolean pacedNow = pacer.applyRate(more || driving, later, b.following, pacedRate, b.externalDemand);
            thermalFrame(more || driving || later || b.following || pacer.touching || pacer.typingNow());
            boolean pacedExit = pacer.consumePacedExit();
            // (how it was made, for what the screen does with it: PresentTracker; a finger down is an interaction even where
            // nothing asks for the next vsync, its moves late by their own shows)
            float modeHz = lastDisplayModeHz;
            FrameMail.Motion motion = new FrameMail.Motion(more || later || driving || b.following || pacer.touching,
                    more || later || driving, b.following, pacedNow, tk.continuityGen, pacer.framePeriod, pacer.topRate,
                    pacer.topRate > 0 && pacer.rateSaid() >= pacer.topRate - 0.5f, glSettling,
                    modeHz > 0f ? modeHz : 0f, b.vsync, b.deadline);
            // (one a native view's picture came with is drawn whatever the app said of it: the picture is put on the surface
            // only as a frame is drawn, NativeViews.latch)
            handOver(b.shows, pacedBefore || pacedNow || pacedExit || tk.picturedPaced, motion,
                    FrameMail.mayQuiet(pictured, mine, setUp, drawnBy));
            long postGen = driveScheduler.afterHandOver(Native.driveActive() && !paused && glAlive);
            if (postGen > 0L) postDriveVsync(postGen);
        } finally {
            buildingFor = -1;
            MBText.flushAhead();
            MBText.endFrame();
        }
        pacer.scheduleNext(more || later);
        NativeViews.framed(more || later);
        frameWorked(System.nanoTime() - began, glWorked.getAndSet(0L));
        if (Host.imeBottom != imeUsed && Host.view == this && !paused) {
            pacer.wantImmediateFrame();
            makeFrame();
        }
    }

    /** Apply the frame's density before the glyph workers are paused for foreground text. */
    private static boolean beginFrame(float d) {
        if (mail.beginFrame()) Native.atlasRetry();
        boolean rescaled = d != appDensity;
        if (rescaled) {
            appDensity = d;
            MBText.densityChanged();
        }
        MBText.beginFrame();
        return rescaled;
    }

    private static boolean frame(float w, float h, float d, double now, double late, boolean rescaled) {
        boolean more = Native.frame(w, h, d, now, late);
        if (rescaled) {
            NativeViews.rescale(d);
            StreamLayer.rescale(d);
        }
        return more;
    }

    /**
     * The frame the app made handed over to the GL thread (the app's thread), to be shown at {@code shows}: with the
     * glyphs it put in the atlases, the picture of it asked (MBText.refFrame) and its frame of a latency run; one still
     * waiting there replaced by it (FrameMail.handOver).
     */
    private void handOver(long shows, boolean paced, FrameMail.Motion motion, boolean mayQuiet) {
        if (mail.handOver(shows, MBText.placed, paced, motion, mayQuiet)) requestRender();
    }

    /** Host self-drive (@hostapi.self_drive): generation-owned Choreographer -> GL thread drawDrive, app thread asleep. */
    private final DriveScheduler driveScheduler = new DriveScheduler();
    // Main-thread only: tracks the currently installed pre-API-33 FrameCallback and its owning generation.
    private Choreographer.FrameCallback driveVsyncCb;
    private long driveVsyncCbGen;

    boolean startDrive(long nativeGen) {
        if (paused || !glAlive || Host.view != this || ONE || shotTaken) return false;
        long postGen = driveScheduler.start(buildingFor >= 0, nativeGen);
        if (postGen > 0L) postDriveVsync(postGen);
        return true;
    }

    private void postDriveVsync(final long gen) {
        Runnable post = () -> {
            if (paused || !glAlive || Host.view != this || gen != driveScheduler.currentGen() || !Native.driveActive()) {
                driveScheduler.abortPost(gen);
                return;
            }
            if (android.os.Build.VERSION.SDK_INT >= 33) {
                Timelines.postDrive(this, gen);
            } else {
                Choreographer.FrameCallback cb = t -> onDriveVsync(t, 0L, gen);
                driveVsyncCb = cb;
                driveVsyncCbGen = gen;
                Choreographer.getInstance().postFrameCallback(cb);
            }
        };
        if (android.os.Looper.myLooper() == android.os.Looper.getMainLooper()) post.run();
        else Host.main.post(post);
    }

    private void cancelDriveVsync(final long stoppedGen) {
        Host.main.post(() -> {
            if (driveVsyncCb != null && driveVsyncCbGen == stoppedGen) {
                Choreographer.getInstance().removeFrameCallback(driveVsyncCb);
                driveVsyncCb = null;
                driveVsyncCbGen = 0L;
            }
        });
    }

    private void stopDrive(boolean wakeApp) {
        long stoppedGen = driveScheduler.stop();
        cancelDriveVsync(stoppedGen);
        if (Native.driveActive()) {
            Native.driveStop();
            if (wakeApp) wantFrame();
        }
    }

    private void onDriveVsync(long frameTimeNs, long showsNs, long gen) {
        if (driveVsyncCbGen == gen) {
            driveVsyncCb = null;
            driveVsyncCbGen = 0L;
        }
        boolean active = !paused && glAlive && Host.view == this && Native.driveActive();
        int act = driveScheduler.onVsync(gen, frameTimeNs, showsNs, active, pacer.appWanted.get());
        if (act == 1) {
            requestRender();
        } else if (act == 2) {
            Native.driveStopGen(gen);
        }
    }

    /** VSync-paced settle wakeup for adaptive glass (main thread Choreographer -> GLThread non-blocking poll -> requestRender only if still settling, capped <= 60 Hz). */
    private final java.util.concurrent.atomic.AtomicBoolean settleScheduled = new java.util.concurrent.atomic.AtomicBoolean();
    private volatile long lastSettleNs;
    private volatile int glDrawGen;
    private volatile int settlePollGen;
    private final Choreographer.FrameCallback settleVsync = this::onSettleVsync;
    private final Runnable pollAdaptiveSettleOnGl = this::pollAdaptiveSettle;

    private void onSettleVsync(long t) {
        if (paused || !glAlive || Host.view != this || !Native.adaptiveSettling()) {
            settleScheduled.set(false);
            return;
        }
        if (t - lastSettleNs < 15_000_000L) {
            Choreographer.getInstance().postFrameCallback(settleVsync);
            return;
        }
        settleScheduled.set(false);
        lastSettleNs = t;
        settlePollGen = glDrawGen;
        queueEvent(pollAdaptiveSettleOnGl);
    }

    private void pollAdaptiveSettle() {
        if (paused || !glAlive || Host.view != this || mine != setUp || !glCurrent()) return;
        if (glDrawGen != settlePollGen) return;
        if (Native.pollAdaptiveSettling()) {
            requestRender();
        } else {
            glSettling = false;
        }
    }

    private void scheduleAdaptiveSettle() {
        if (paused || !glAlive) return;
        if (settleScheduled.compareAndSet(false, true)) {
            Host.main.post(() -> {
                if (paused || !glAlive || Host.view != this) {
                    settleScheduled.set(false);
                    return;
                }
                Choreographer.getInstance().postFrameCallback(settleVsync);
            });
        }
    }

    /** The GL thread's time drawing the last frame (ns), told to the system with the app's (frameWorked). */
    private final java.util.concurrent.atomic.AtomicLong glWorked = new java.util.concurrent.atomic.AtomicLong();
    /** Last dual GL timing reading (work vs raw wall, paced/swap flags) for diagnostics. */
    private volatile FramePacer.GlTiming lastGlTiming;
    private long lastPacedWallLogNs;

    // Pending post-eglSwapBuffers timing (GL thread only): GLSurfaceView.GLThread drains mEventQueue right after
    // mEglHelper.swap() without triggering another render, so afterSwap captures GPU backpressure in eglSwapBuffers.
    private boolean swapPending;
    /** The frame swapped is the one PresentTracker was told of last. */
    private boolean swapTracked;
    private boolean swapHadApp;
    private boolean firstAppFrameSwapped;
    private volatile Runnable onFirstFrame;
    private long swapD0, swapEnd, swapCpu0, swapCpuEnd;
    private boolean swapPaced;
    private int swapDropped, swapCtx;
    private final Runnable afterSwap = this::finishSwap;

    /** Registers a one-shot callback invoked on the main thread after the first app frame swaps onto the surface. */
    void onFirstFrame(Runnable r) {
        onFirstFrame = r;
    }

    private void notifyFirstFrame() {
        if (firstAppFrameSwapped) return;
        firstAppFrameSwapped = true;
        Runnable cb = onFirstFrame;
        onFirstFrame = null;
        if (cb != null) Host.main.post(cb);
    }

    private void recordGlTiming(FramePacer.GlTiming timing, int dropped) {
        lastGlTiming = timing;
        glWorked.set(timing.workNs);
        glDrawn(timing.workNs / 1e6, timing.rawWallNs / 1e6, timing.paced, timing.swapMeasured, dropped);
        if (timing.paced && timing.rawWallNs >= 24_000_000L) {
            long now = System.nanoTime();
            if (lastPacedWallLogNs == 0L || now - lastPacedWallLogNs >= 5_000_000_000L) {
                lastPacedWallLogNs = now;
                Host.log(String.format(java.util.Locale.US,
                        "gl paced: work=%.1fms raw_wall=%.1fms swap=%s",
                        timing.workNs / 1e6, timing.rawWallNs / 1e6, timing.swapMeasured ? "yes" : "draw_only"));
            }
        }
    }

    private void finishSwap() {
        if (!swapPending) return;
        swapPending = false;
        if (swapHadApp) notifyFirstFrame();
        if (paused || !glAlive || mine != swapCtx || !glCurrent()) {
            mail.takeDropped();
            if (!paused && !imageUploads.isEmpty()) scheduleImageUploadNextVsync();
            return;
        }
        // (right after the swap, the context current: a frame timed by stage has its swap stage ended, gles_render.h)
        Native.gpuStagesSwapped();
        long s1 = System.nanoTime();
        long cpu1 = android.os.Debug.threadCpuTimeNanos();
        // Attribute frames overwritten during eglSwapBuffers() to this swap rather than spilling them onto the next frame.
        int dropped = swapDropped + mail.takeDropped();
        boolean paced = FramePacer.isPacedTiming(swapPaced, pacer.framePeriod, pacer.topRate);
        FramePacer.GlTiming timing = FramePacer.measureGl(
                swapD0, swapEnd, s1, FramePacer.cpuDeltaNanos(swapCpu0, cpu1), paced, true);
        recordGlTiming(timing, dropped);
        lastSwapNs = s1;
        if (swapTracked) present.swappedLast(s1, FramePacer.cpuDeltaNanos(swapCpu0, cpu1));
        presentPoll();
        drainImageUploads();
    }

    /**
     * A frame drawn on the GL thread: {@code ms} is GL work duration (non-paced wall time or paced CPU/draw-only
     * fallback), {@code rawWallMs} is raw wall time, {@code paced} and {@code swapMeasured} record how it was
     * measured, and {@code dropped} is frames handed over since the last never drawn (android_host.c).
     */
    private static native void glDrawn(double ms, double rawWallMs, boolean paced, boolean swapMeasured, int dropped);

    /**
     * What the screen did with the frames swapped since the last said (PresentTracker.take's {@link
     * PresentTracker#FIELDS} fields), added to what the app's thread takes next (android_host.c, @hostapi.present_sample).
     */
    private static native void glPresentDelta(double[] delta);

    // ---- what the screen did with the frames swapped (GL thread): PresentTracker ----

    private final PresentTracker present = new PresentTracker();
    private final double[] presentDelta = new double[PresentTracker.FIELDS];
    private static final PresentTracker.Times presentTimes = Native::latencyTimes;
    /** Whether the swaps' ids are asked for: not once the system said it has no EGL, no extension, or keeps no times. */
    private boolean presentIds = true;
    /** A continuity broken on the main thread (a pause, a surface gone or made): the GL thread lets the frames go. */
    private volatile boolean presentResetAsked;
    private final java.util.concurrent.atomic.AtomicBoolean presentPollPosted = new java.util.concurrent.atomic.AtomicBoolean();
    private final Runnable presentPollOnGl = () -> {
        if (!paused && glAlive && mine == setUp && Host.view == this && glCurrent()) presentPoll();
    };

    /** The frames in flight let go uncounted, the ids asked for again (GL thread: a surface made, or back). */
    private void presentReset() {
        presentResetAsked = false;
        present.reset();
        presentIds = true;
    }

    /**
     * What the system says of the frames in flight read (GL thread, its surface current; never blocks), what settled
     * told the app's thread at once; frames still in flight looked at again a while later should no frame come.
     */
    private void presentPoll() {
        if (presentResetAsked) {
            presentResetAsked = false;
            present.reset();
        }
        // A settling redraw can have a delta even without a frame id.
        if (present.inFlight() > 0) present.poll(presentTimes, System.nanoTime());
        if (present.take(presentDelta)) glPresentDelta(presentDelta);
        if (present.inFlight() > 0 && presentPollPosted.compareAndSet(false, true)) {
            Host.main.postDelayed(() -> {
                presentPollPosted.set(false);
                if (!paused && glAlive) queueEvent(presentPollOnGl);
            }, 100);
        }
    }

    /**
     * The id of the swap about to present the app's frame taken (GL thread; Long.MIN_VALUE none asked): asked once per
     * swap, and no more once the system said it cannot give one (no EGL -2, no extension -3, no times kept -4).
     */
    private long presentFrameId(FrameMail.Taken<MBText.Placed> t) {
        if (!t.took || t.motion == null || !presentIds) return Long.MIN_VALUE;
        long id = Native.latencyFrame();
        if (id == -2 || id == -3 || id == -4) presentIds = false;
        return id;
    }

    private final Runnable retryAtlas = () -> postToApp(this::wantFrame);

    static boolean allowPartialAtlas() {
        return mail.allowPartialAtlas(Native.atlasLowered(false));
    }

    static boolean uploadedInline(boolean lost, boolean presenting) {
        MBView v = Host.view;
        boolean lowered = lost && Native.atlasLowered(true);
        return v == null ? lost : mail.uploadedInline(lost, lowered, presenting, v.retryAtlas);
    }

    /** GL thread, including drive, redraw and synchronous reads. A failed upload still consumes all its glyphs. */
    private boolean upload(FrameMail.Taken<MBText.Placed> t) {
        boolean lost = MBText.upload(t.glyphs);
        return mail.uploaded(t, lost, lost && Native.atlasLowered(true), retryAtlas);
    }

    /**
     * The frame handed over drawn (GL thread), the GL thread's queue's tasks before it done first and those after it
     * after, and what the frames it took the place of used let go once it is drawn; else the frame kept drawn again (a
     * native view's picture changed, or the surface asks for a frame: GLSurfaceView swaps whatever this draws). A new
     * surface's first frame, or one at a new size, waits a while for the app's.
     */
    private void drawOnGl() {
        if (swapPending) {
            swapPending = false;
            if (swapHadApp) notifyFirstFrame();
            if (!paused && glAlive && mine == swapCtx) {
                int dropped = swapDropped + mail.takeDropped();
                boolean paced = FramePacer.isPacedTiming(swapPaced, pacer.framePeriod, pacer.topRate);
                FramePacer.GlTiming timing = FramePacer.measureGl(
                        swapD0, swapEnd, swapEnd, FramePacer.cpuDeltaNanos(swapCpu0, swapCpuEnd), paced, false);
                recordGlTiming(timing, dropped);
            } else {
                mail.takeDropped();
            }
        }
        if (mine != setUp) {
            // another view set the drawing up in its own context since this one did (an OverActivity came and went):
            // set up again here, at this view's size, and the app's frame made for it
            Native.surfaceCreated();
            trimPending = false;
            Native.resize(getWidth(), getHeight());
            mine = ++setUp;
            contextMade(true);
            presentReset();
            fresh.accumulateAndGet(100, Math::max);
        } else if (glAlive && trimPending) {
            trimPending = false;
            Native.trim();
        }
        presentPoll();
        mail.awaitFresh(fresh.getAndSet(0), MBView::glSyncDue);
        long d0 = System.nanoTime();
        long cpu0 = android.os.Debug.threadCpuTimeNanos();
        boolean pacedAtStart = pacer.isPacedActive();
        FrameMail.Taken<MBText.Placed> t = mail.take();
        if (t.wakeForBacklog) wantFrame();
        boolean framePaced = FramePacer.isPacedTiming(
                (t.took || t.redraw) ? t.paced : pacedAtStart, pacer.framePeriod, pacer.topRate);
        // what the app asked of the context before this frame: done first (a stream's frame latched, a texture made)
        if (t.took) mail.runTasks(t.seq);
        // the native views' pictures come since the last frame, for this one to draw where it shows them
        boolean nativeLatched = NativeViews.latch();
        long driveShows = 0L;
        DriveScheduler.Pending dp = t.took ? null : driveScheduler.takePending();
        if (!t.took) t.glyphs = mail.takeGlyphs();
        boolean onlySettling = !t.took && dp == null && !t.redraw && !nativeLatched && t.glyphs.isEmpty();
        boolean rejected = upload(t);
        if (rejected) {
            // GLSurfaceView swaps on return. Fill the back buffer from the frame we kept before this take.
            Native.atlasFallback(t.took);
            mail.keepPictures(t);
        }
        if (t.took) {
            if (!rejected) Native.draw(t.redraw ? 0 : viewGen);
            long rearm = driveScheduler.onAppFrameDrawn(!rejected && !paused && glAlive && Native.driveActive(),
                    pacer.appWanted.get());
            if (rearm > 0L) postDriveVsync(rearm);
        } else if (!rejected) {
            if (dp != null) {
                double atMs = dp.vsyncNs / 1e6;
                int res = Native.drawDrive(dp.gen, atMs, viewGen);
                if (res == 1) {
                    pacer.telemetry.noteDrivenAt(atMs);
                    driveShows = dp.showsNs;
                    present.noteHostFrame();
                    long nextGen = driveScheduler.afterDriveDrawn(dp.gen, !paused && glAlive && Native.driveActive(), pacer.appWanted.get());
                    if (nextGen > 0L) postDriveVsync(nextGen);
                } else if (res == 0) {
                    Native.redraw(0);
                    final long endedGen = dp.gen;
                    if (driveScheduler.requestEndWake(endedGen)) {
                        postToApp(() -> {
                            if (driveScheduler.consumeEndWake(endedGen)) wantFrame();
                        });
                    }
                } else {
                    // Stale generation (-1): handover B is active; keep swap valid without disturbing B or waking app.
                    Native.redraw(0);
                }
            } else {
                Native.redraw(onlySettling ? viewGen : 0);
            }
        }
        if (!rejected) drawnBy = mine;
        glDrawGen++;
        int mailDropped = mail.takeDropped();
        gpuErrors();
        boolean settlingNow = !rejected && Native.adaptiveSettling();
        if (onlySettling && (settlingNow || glSettling)) present.noteSettlingRedraw();
        glSettling = settlingNow;
        if (settlingNow && pacer.isPacedActive() && liftPending.compareAndSet(false, true)) {
            postToApp(() -> {
                liftPending.set(false);
                pacer.recheckRate();
            });
        }
        if (settlingNow) {
            if (t.took) lastSettleNs = System.nanoTime();
            scheduleAdaptiveSettle();
        }
        // what the frames it took the place of on the screen used, and this one does not: let go now
        mail.runAll(t.retire);
        showAt(t.shows != 0L ? t.shows : driveShows);
        if (t.ref != null) MBText.frameDrawn(t.ref);
        // (the swap's id asked once, for both what the screen does with it and a latency run's frame)
        long frameId = rejected ? Long.MIN_VALUE : presentFrameId(t);
        Latency.frameEnds(t.lat, frameId);
        // what the app asked of it after: done now, but for what follows a frame handed over meanwhile
        mail.runTasks(mail.pendingSeqNow());
        // (the GL thread's time drawing and swapping it, its waiting for the app's frame left out, and the frames
        // handed over never drawn since the last: @hostapi.gpu_ms, @hostapi.frames_dropped)
        swapD0 = d0;
        swapEnd = System.nanoTime();
        swapCpu0 = cpu0;
        swapCpuEnd = android.os.Debug.threadCpuTimeNanos();
        swapPaced = framePaced;
        swapTracked = frameId >= 0;
        if (frameId >= 0) {
            FrameMail.Motion mo = t.motion;
            // (jank: never for a frame made under the low-rate vote itself, its own; the GPU's time: the sleep of any
            // swap timed as paced left out, framePaced, as the GL's work is)
            present.submit(frameId, d0, swapEnd, FramePacer.cpuDeltaNanos(cpu0, swapCpuEnd), t.shows, mo.periodNs,
                    mo.topRate, mo.continuityGen, mo.paced, framePaced, mo.active, mo.askedNext, mo.following,
                    t.afterQuiet, swapEnd, mo.voteTop, mo.settling, mo.displayModeHz, mo.deadlineNs, mo.vsyncNs,
                    t.replaced);
            present.timedLast(Native.gpuStagesTimedLast());
        }
        swapDropped = mailDropped + (rejected && t.took ? 1 : 0);
        swapCtx = mine;
        swapHadApp = t.took && !rejected;
        swapPending = true;
        queueEvent(afterSwap);
    }

    // Per-call glSync coordinator so surfaceDestroyed() / onPause() wake blocked waiters immediately without
    // holding a lock across Native.glSyncJob().
    private static final GlSyncCoordinator glSyncCoord = new GlSyncCoordinator(Native::glSyncStillWaiting);

    private static void abortGlSync() {
        glSyncCoord.abortAll();
    }

    /** What the app's thread waits for of the GL thread (glSyncJob) done ahead of the queue, which finds it done. */
    private static void glSyncDue() {
        glSyncCoord.runUnstarted(MBView::glTasksDue);
    }

    /**
     * What the app's thread waits for of the GL context (android_host.c gl_sync: readbacks and queries): executed on
     * the GL thread with an owned native job handle so timeout/pause can return immediately without aliasing caller
     * memory. Returns {@link GlSyncCoordinator#NOT_ENQUEUED} (0) if not queued (caller drops both refs; as it does
     * where this throws, which is only ever before it is), {@link GlSyncCoordinator#COMPLETED} (1) if completed, or
     * {@link GlSyncCoordinator#ABORTED} (2) or {@link GlSyncCoordinator#TIMED_OUT} (3) after enqueue (caller cancels
     * and drops its ref; GL task frees on completion).
     */
    static int glSyncJob(final long job, final int kind) {
        final MBView v = Host.view;
        if (v == null) return GlSyncCoordinator.NOT_ENQUEUED;
        final boolean windowRead = (kind == 1);
        // Hand unpublished glyphs through FrameMail's ordered glyph queue so they stay strictly
        // after any pending frame's glyphs (page-count ops and reused slots) and survive timeouts.
        if (!MBText.placed.isEmpty()) {
            mail.glyphsOnly(MBText.placed);
        }
        final java.util.concurrent.atomic.AtomicBoolean glRefReleased =
                new java.util.concurrent.atomic.AtomicBoolean();
        final java.util.concurrent.atomic.AtomicBoolean ranNative =
                new java.util.concurrent.atomic.AtomicBoolean();
        Runnable releaseSkip = () -> {
            if (glRefReleased.compareAndSet(false, true)) {
                Native.glSyncFinish(job, false);
            }
        };
        int rc = glSyncCoord.submit(
                () -> v.glAlive && !v.paused,
                GlSyncCoordinator.BEGIN_MS,
                r -> {
                    v.queueEvent(r);
                    mail.glAsked();
                    return true;
                },
                () -> {
                    Native.glSyncBegan(job);
                    if (!glCurrent()) {
                        return false;
                    }
                    FrameMail.Taken<MBText.Placed> t = windowRead ? mail.takeForSync() : mail.takeForNonWindowSync();
                    if (t.took) {
                        Latency.frameEnds(t.lat);
                    }
                    mail.runForRead(t);
                    boolean rejected = v.upload(t);
                    imageUploads.drainAll(MBView::logGlTaskError);
                    ranNative.set(true);
                    Native.glSyncRun(job, rejected);
                    if (mail.clear3dBacklog()) v.wantFrame();
                    return true;
                },
                releaseSkip,
                () -> {
                    if (glRefReleased.compareAndSet(false, true)) {
                        Native.glSyncFinish(job, ranNative.get() && glCurrent());
                    }
                },
                () -> {
                    if (glRefReleased.compareAndSet(false, true)) {
                        Native.glSyncFinish(job, false);
                    }
                },
                v::requestRender);
        return rc;
    }

    // ---- the drawing threads, as the system's own ----

    /**
     * The app's thread builds and lays out every frame, the GL thread draws it: what Compose's UI thread and HWUI's
     * RenderThread do between them. GLSurfaceView makes the GL thread a plain thread (nice 0), while the system raises
     * the app in front's UI thread and RenderThread (THREAD_PRIORITY_TOP_APP_BOOST, or SCHED_FIFO) and its scheduler
     * and governor favour them: a frame could wait behind the core's thread, pictures decoding and the system's own
     * work, on whatever core and clock the phone gave it. Both raised as display threads, and their work per frame
     * told to the system together (ADPF's PerformanceHintManager, as HWUI tells its frames' since Android 12: one
     * session of both threads) against the display's frame, so the CPUs they run on are clocked for it as it heats.
     */
    private void drawingThread() {
        try {
            android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_URGENT_DISPLAY);
        } catch (RuntimeException e) {
            Host.log("drawing thread: priority: " + e);
        }
    }

    private void refreshDrawingThreads(boolean wasAlive) {
        boolean refresh = adpf.surfaceReady(android.os.Process.myTid(), wasAlive);
        glAlive = true; // Publish the new tid before the logic thread observes a live surface.
        if (!refresh) return;
        if (ONE) refreshHints();
        else postToApp(this::refreshHints);
    }

    private void refreshHints() {
        if (!paused && glAlive) hintsFor(adpfTargetNow());
    }

    /** Adapter loaded only on API 31+ to keep PerformanceHintManager.Session out of API 30 verification. */
    private static final class HintsAdapter implements FrameTelemetry.AdpfSession {
        private final android.os.PerformanceHintManager.Session session;

        HintsAdapter(android.os.PerformanceHintManager.Session session) {
            this.session = session;
        }

        @Override public void updateTargetWorkDuration(long nanos) {
            session.updateTargetWorkDuration(nanos);
        }

        @Override public void reportActualWorkDuration(long nanos) {
            session.reportActualWorkDuration(nanos);
        }

        static void closeSession(android.os.PerformanceHintManager.Session session) {
            session.close();
        }
    }

    private static volatile java.util.concurrent.ExecutorService adpfExecutor;

    private static java.util.concurrent.ExecutorService adpfExecutor() {
        java.util.concurrent.ExecutorService exec = adpfExecutor;
        if (exec == null) {
            synchronized (MBView.class) {
                exec = adpfExecutor;
                if (exec == null) {
                    exec = java.util.concurrent.Executors.newSingleThreadExecutor(r -> {
                        Thread t = new Thread(r, "invar-adpf");
                        t.setDaemon(true);
                        return t;
                    });
                    adpfExecutor = exec;
                }
            }
        }
        return exec;
    }

    private long adpfTargetNow() {
        return adpf.targetNanos(
                pacer.framePeriod, pacer.topRate, pacer.isPacedActive(), pacer.touching, pacer.rateSaid());
    }

    private void closeHints() {
        if (asyncHints != null) {
            asyncHints.close();
            asyncHints = null;
        }
        hintSession = null;
        adpf.reset();
    }

    private void wakeHints() {
        if (paused) return;
        boolean created = hintsFor(adpfTargetNow());
        adpf.wake(pacer.framePeriod, pacer.topRate, pacer.isPacedActive(), pacer.touching, pacer.rateSaid(),
                created, hintSession);
    }

    private void boostOnTouch(boolean fromPaced) {
        if (paused) return;
        long now = System.nanoTime();
        if (!adpf.beginTouchBoost(fromPaced, now, pacer.framePeriod, pacer.topRate)) return;
        wakeHints();
        adpf.lastFrameWorkedNs = now;
    }

    /** One session for the current drawing threads (a session per thread set: GLSurfaceView starts another GL thread as the view is shown again). */
    private boolean hintsFor(long target) {
        if (android.os.Build.VERSION.SDK_INT < 31) return false;
        int[] tids = adpf.changedThreads(ONE, logicTid, glAlive);
        if (tids == null) return false;
        if (asyncHints != null) {
            asyncHints.close();
            asyncHints = null;
        }
        hintSession = null;
        android.os.PerformanceHintManager.Session raw = null;
        android.os.PerformanceHintManager pm = getContext().getSystemService(android.os.PerformanceHintManager.class);
        try {
            raw = pm == null ? null : pm.createHintSession(tids, target);
        } catch (RuntimeException e) {
            Host.log("drawing thread: hints: " + e);
        }
        if (raw != null) {
            final android.os.PerformanceHintManager.Session session = raw;
            asyncHints = new FrameTelemetry.AsyncAdpfSession(
                    new HintsAdapter(session), () -> HintsAdapter.closeSession(session), adpfExecutor());
            hintSession = asyncHints;
        }
        return adpf.onSessionCreated(target, hintSession);
    }

    /** The system told what the drawing threads' work over a frame (null: Android before 12, or a phone without ADPF). */
    private FrameTelemetry.AsyncAdpfSession asyncHints;
    private FrameTelemetry.AdpfSession hintSession;
    private final FramePacer.AdpfState adpf = new FramePacer.AdpfState();
    /** The display's frame, ms (FramePacer's framePeriod). */
    double framePeriodMs() {
        return pacer.framePeriod / 1e6;
    }

    private final android.hardware.display.DisplayManager.DisplayListener displays =
            new android.hardware.display.DisplayManager.DisplayListener() {
                @Override public void onDisplayAdded(int id) {}

                @Override public void onDisplayRemoved(int id) {}

                @Override public void onDisplayChanged(int id) {
                    readFramePeriod();
                }
            };

    /**
     * A frame drawn told to Host.thermal (drawing thread, after its rate said): the display's rate as its vsyncs come,
     * its highest, and whether the app actively requests that rate, for a high-refresh display held low for heat.
     */
    private void thermalFrame(boolean activeHighDemand) {
        long period = pacer.framePeriod;
        float top = pacer.topRate, said = pacer.rateSaid();
        Host.thermal.frame(displayOn, period > 0 ? (float) (1e9 / period) : 0f, top,
                ThermalState.askingTop(activeHighDemand, top, said), System.nanoTime());
    }

    /** The display the view is on (main thread, as it is attached or its display changes; 0 none), for thermalFrame. */
    private volatile int displayOn;

    private void readFramePeriod() {
        android.view.Display d = getDisplay();
        displayOn = d != null ? d.getDisplayId() : 0;
        if (d != null && d.getRefreshRate() > 1) pacer.framePeriod = (long) (1e9 / d.getRefreshRate());
        if (d == null) return;
        // the highest rate the display shows at the size it has now (another size is another mode, not a rate)
        android.view.Display.Mode m = d.getMode();
        float top = 0;
        for (android.view.Display.Mode o : d.getSupportedModes()) {
            if (o.getPhysicalWidth() == m.getPhysicalWidth() && o.getPhysicalHeight() == m.getPhysicalHeight())
                top = Math.max(top, o.getRefreshRate());
        }
        pacer.topRate = top;
        FramePacer.DisplayShape shape = new FramePacer.DisplayShape(
                d.getDisplayId(), m.getPhysicalWidth(), m.getPhysicalHeight(), d.getRotation());
        // a fold, another display or the phone turned, the surface kept: the rate said may be dropped with the old one
        if (shape.movedFrom(displayShape)) postToApp(pacer::displayChanged);
        displayShape = shape;
        float curHz = d.getRefreshRate();
        int curModeId = m.getModeId();
        if (curHz > 0f) {
            boolean first = lastDisplayModeId == -1;
            boolean changed = !first && (curModeId != lastDisplayModeId || curHz != lastDisplayModeHz);
            if (first || changed) {
                lastDisplayModeId = curModeId;
                lastDisplayModeHz = curHz;
                Native.displayModeDiag(curHz, changed);
            }
        }
    }

    /** The display as last read (main thread; null till attached): readFramePeriod's DisplayShape. */
    private FramePacer.DisplayShape displayShape;
    private int lastDisplayModeId = -1;
    /** Written by readFramePeriod (main thread), read as the app's thread makes a frame's Motion. */
    private volatile float lastDisplayModeHz = -1f;

    // ---- the display's rate ----

    /** The surface says the display's rate {@code rate} (0: nothing), as FramePacer asks (drawing thread). */
    private boolean surfaceRate(float rate) {
        if (android.os.Build.VERSION.SDK_INT < 30) return false;
        android.view.Surface s = getHolder().getSurface();
        if (s == null || !s.isValid()) return false;
        try {
            s.setFrameRate(rate, android.view.Surface.FRAME_RATE_COMPATIBILITY_DEFAULT);
            Native.surfaceRateDiag(rate);
            return true;
        } catch (RuntimeException e) {
            Host.log("display rate: " + e);
            return false;
        }
    }

    /**
     * Whether the app's field is open for typing: it has the focus, or the soft keyboard is up over it. Typed into is
     * narrower (FramePacer.typingNow): open, and a key struck within FramePacer.TYPING_BURST_NS or the keyboard
     * moving. Its frames come as keys are struck, its fingers on the keyboard's window, so neither a motion nor a touch
     * of this surface says the display's highest rate for them: typing does, as a finger down does, and lets it go
     * once the keys stop, though the field keeps the focus and the keyboard stays up (a page read below it).
     */
    private static boolean fieldOpen() {
        return Host.imeActive || Host.imeVisible;
    }

    /** The field's typing begun or ended (MainActivity, as the keyboard shows or goes): the rate said or let go from now. */
    void typingChanged() {
        onApp(pacer::typingChanged);
    }

    void setImeMoving(boolean moving) {
        pacer.setImeMoving(moving);
        typingChanged();
    }

    /**
     * A key struck or an edit of the field's taken (the app's thread, inside what toApp runs, once it checked the edit
     * is still the field's: its view and input session current): typing begun or kept on (FramePacer.typed).
     * Read-only actions (copy, select all) and edits gone stale are not typing.
     */
    void typedNow() {
        if (pacer.typed()) pacer.typingChanged();
    }

    /**
     * The soft keyboard asked to show or beginning to move (main thread): ADPF session woken with a full target budget
     * and the display's highest rate asked before its first inset step arrives, so the logic and GL threads are not
     * preempted while the input method starts up.
     */
    void imeMovingStarted() {
        if (paused) return;
        if (!ONE && logic != null) {
            logic.post(() -> {
                wakeHints();
                pacer.sayRate(true);
            });
        } else {
            queueEvent(() -> {
                wakeHints();
                pacer.sayRate(true);
            });
        }
    }

    @Override
    protected void onAttachedToWindow() {
        super.onAttachedToWindow();
        readFramePeriod();
        android.hardware.display.DisplayManager dm = getContext().getSystemService(android.hardware.display.DisplayManager.class);
        if (dm != null) dm.registerDisplayListener(displays, Host.main);
    }

    @Override
    protected void onDetachedFromWindow() {
        stopDrive(false);
        abortGlSync();
        if (settleScheduled.getAndSet(false)) {
            Host.main.post(() -> Choreographer.getInstance().removeFrameCallback(settleVsync));
        }
        android.hardware.display.DisplayManager dm = getContext().getSystemService(android.hardware.display.DisplayManager.class);
        if (dm != null) dm.unregisterDisplayListener(displays);
        displayShape = null;
        lastDisplayModeId = -1;
        lastDisplayModeHz = -1f;
        super.onDetachedFromWindow();
        glSyncCoord.discardUnstarted();
    }

    /**
     * A frame's work done (the app's thread; with ONE the GL thread): how long making it took and how long the GL
     * thread took drawing the last ({@code gl}), the longer told, against 70% of the display's frame as it is now. The
     * system clocks the CPUs so that a frame takes about as long as its target, one a little over as often as one a
     * little under; one over the display's frame misses the next vsync, so the target leaves room under it, as HWUI's
     * does (its frames' targets are 70% of their time).
     */
    private void frameWorked(long nanos, long gl) {
        adpf.frameWorked(nanos, gl, System.nanoTime(), pacer.framePeriod, pacer.topRate,
                pacer.isPacedActive(), pacer.touching, pacer.rateSaid(), hintSession);
    }

    // ---- the system's back ----

    /** What the system's back said (main thread), each with when (System.nanoTime) and its kind, x, progress, edge. */
    private final ArrayDeque<double[]> backs = new ArrayDeque<>();

    /**
     * The system's back (MainActivity's OnBackAnimationCallback, main thread), x in dp: drawn by the first frame whose
     * vsync is later than when it was said. Its gesture's steps come from the system's spring (BackProgressAnimator)
     * in a vsync's animation phase, as that vsync's frame (asked for in the same phase: vsync, below) may already be
     * drawing on the GL thread. Handed to the GL thread at once, a step went into that frame or the next as the two
     * threads raced: a frame got none, the next two, and the page following the finger stood still for a frame and
     * jumped two. A finger's touches come in the vsync's input phase, before its frame is asked for, and do not race.
     */
    void back(int kind, float x, float progress, int edge) {
        stopDrive(true);
        synchronized (backs) {
            backs.add(new double[] {System.nanoTime(), kind, x, progress, edge});
        }
        wantFrame();
    }

    /** Hands the app the backs said before {@code before} (ns), in order (the app's thread: the GL thread with ONE); whether any is left for later. */
    private boolean takeBacks(long before) {
        while (true) {
            double[] b;
            synchronized (backs) {
                b = backs.peek();
                if (b == null) return false;
                if (b[0] >= before) return true;
                backs.poll();
            }
            Native.back((int) b[1], (float) b[2], (float) b[3], (int) b[4]);
        }
    }

    // ---- vsync ----

    /** A vsync asked for (FramePacer's postVsync) told to the pacer as it comes, carrying its generation token. */
    private void postVsync(long gen) {
        if (android.os.Build.VERSION.SDK_INT >= 33) Timelines.post(this, gen);
        else Choreographer.getInstance().postFrameCallback(t -> pacer.vsyncCame(t, 0, gen));
    }

    /** Android 13's vsync with its frame's timelines: a class of its own, loaded only there (older have no VsyncCallback). */
    private static final class Timelines {
        static void post(MBView v, long gen) {
            Choreographer.getInstance().postVsyncCallback(d -> {
                Choreographer.FrameTimeline own = d.getPreferredFrameTimeline();
                long shows = own.getExpectedPresentationTimeNanos(), deadline = own.getDeadlineNanos();
                // the display's frame now, as far apart as its timelines are: the rate the app's frames are shown
                // at (since Android 16 the display's listener is told no change of rate unless it asks, so the
                // frame read as the view was shown, at 60 Hz, stayed while the display went to 120 as the app
                // moved); taken as the rate changes, not as the compositor's guess of it moves by a little
                Choreographer.FrameTimeline[] tl = d.getFrameTimelines();
                long period = tl.length > 1
                        ? tl[1].getExpectedPresentationTimeNanos() - tl[0].getExpectedPresentationTimeNanos() : 0;
                if (period > 0 && Math.abs(period - v.pacer.framePeriod) * 16 > v.pacer.framePeriod) v.pacer.framePeriod = period;
                v.pacer.vsyncCame(d.getFrameTimeNanos(), shows, deadline, gen);
            });
        }

        static void postDrive(MBView v, long gen) {
            Choreographer.getInstance().postVsyncCallback(d -> {
                long shows = d.getPreferredFrameTimeline().getExpectedPresentationTimeNanos();
                Choreographer.FrameTimeline[] tl = d.getFrameTimelines();
                long period = tl.length > 1
                        ? tl[1].getExpectedPresentationTimeNanos() - tl[0].getExpectedPresentationTimeNanos() : 0;
                if (period > 0 && Math.abs(period - v.pacer.framePeriod) * 16 > v.pacer.framePeriod) v.pacer.framePeriod = period;
                v.onDriveVsync(d.getFrameTimeNanos(), shows, gen);
            });
        }

        static void postWake(MBView v, FramePacer.WakeReq req) {
            Choreographer.getInstance().postVsyncCallback(new Choreographer.VsyncCallback() {
                @Override
                public void onVsync(Choreographer.FrameData d) {
                    if (v.shotTaken) return;
                    Choreographer.FrameTimeline own = d.getPreferredFrameTimeline();
                    long shows = own.getExpectedPresentationTimeNanos(), deadline = own.getDeadlineNanos();
                    Choreographer.FrameTimeline[] tl = d.getFrameTimelines();
                    long period = tl.length > 1
                            ? tl[1].getExpectedPresentationTimeNanos() - tl[0].getExpectedPresentationTimeNanos() : 0;
                    if (period > 0 && Math.abs(period - v.pacer.framePeriod) * 16 > v.pacer.framePeriod) v.pacer.framePeriod = period;
                    if (v.pacer.fireWake(req, d.getFrameTimeNanos(), shows, deadline) == 1) {
                        Choreographer.getInstance().postVsyncCallback(this);
                    }
                }
            });
        }
    }

    /**
     * The frame being drawn (GL thread, before GLSurfaceView swaps it) shown at the refresh its vsync's timeline says
     * ({@code shows}, vsyncAt's), not sooner; at once where none is said (0: before Android 13, the keyboard's frames).
     * A frame of the system's own carries its vsync's timeline, and the compositor holds it until that refresh however
     * soon it is ready. One drawn here carried nothing and was shown at the first refresh after it was ready: at 120 Hz,
     * a frame drawn in a little less than a refresh was shown a refresh sooner after its vsync than one drawn in a little
     * more, so what moved went by uneven steps and the words shook. Held so, every frame is shown as long after its
     * vsync as the others. (Said half a refresh before it, as the compositor takes a frame at the first refresh after
     * the time it is given and its moments and the timeline's may be apart by a little; said on every frame, as the
     * surface keeps the last time given.)
     */
    private void showAt(long shows) {
        if (android.os.Build.VERSION.SDK_INT < 33) return;
        long at = shows != 0 ? shows - pacer.framePeriod / 2 : System.nanoTime();
        android.opengl.EGLExt.eglPresentationTimeANDROID(android.opengl.EGL14.eglGetCurrentDisplay(),
                android.opengl.EGL14.eglGetCurrentSurface(android.opengl.EGL14.EGL_DRAW), at);
    }

    /**
     * A frame now, at the vsync being drawn (main thread, within a Choreographer frame: the keyboard's motion said by
     * WindowInsetsAnimation's onProgress), not the next: what rides on the keyboard drawn in the frame the system
     * moves the keyboard in, not a vsync behind it.
     */
    void frameNow() {
        if (shotTaken) return;
        pacer.frameNow();
    }

    /** The time of the frame being built (ms, System.nanoTime's clock), what a wait counts from, or -1. */
    volatile double buildingFor = -1;

    /** The rate the frame being built said what moves on by the clock needs (framesPaced; 0: none), GL thread. */
    private float pacedRate;

    /** Atomically schedules or upgrades a timed wake request in FramePacer (posted by Host.scheduleWake). */
    FramePacer.WakeReq scheduleWakeReq(double at, boolean pacedOnly) {
        return pacer.scheduleWake(at, pacedOnly);
    }

    /**
     * A frame for what moves on by the clock that needs only {@code hz} frames a second (Host.framesPaced, GL thread, in
     * the frame being built): woken for (Host.scheduleWake) at the vsync a whole number of the display's fastest frames on,
     * as near {@code hz} as they come, the vsyncs between drawing nothing, and that rate said of the display as the
     * frame ends (FramePacer.ended); false where that is every vsync (the display no faster than it), the next asked.
     */
    boolean framesPaced(double hz) {
        float top = pacer.topRate > 0 ? pacer.topRate : (float) (1000.0 / framePeriodMs());
        long every = hz > 0 ? Math.round(top / hz) : 1;
        if (every <= 1 || buildingFor < 0) return false;
        pacedRate = top / every;
        // (half a display frame short of it: the vsync at it, whatever its time's rounding)
        Host.scheduleWake(this, (every - 0.5) * 1000.0 / top, true);
        return true;
    }

    /**
     * The frame for {@code req} drawn (main thread, a little before it): evaluated via FramePacer.fireWake so the wake
     * delivers directly on the first due vsync ({@code vsyncNs / 1e6 >= req.at}, with timelines on API 33+).
     */
    void wakeAt(FramePacer.WakeReq req) {
        if (shotTaken || !pacer.isWakeCurrent(req)) return;
        if (android.os.Build.VERSION.SDK_INT >= 33) {
            Timelines.postWake(this, req);
            return;
        }
        Choreographer.getInstance().postFrameCallback(new Choreographer.FrameCallback() {
            @Override
            public void doFrame(long t) {
                if (shotTaken) return;
                if (pacer.fireWake(req, t, 0) == 1) {
                    Choreographer.getInstance().postFrameCallback(this);
                }
            }
        });
    }

    /** A frame at the next vsync (from any thread). */
    void wantFrame() {
        if (shotTaken) return;
        pacer.wantFrame();
    }

    /**
     * A native view's new picture to show (NativeViews.Picture, from any thread): the last frame drawn again at the next
     * vsync, with it, unless the app has asked for a frame by then.
     */
    void pictureFrame() {
        if (shotTaken) return;
        boolean wasPaced = pacer.isPacedActive();
        notePictureActivity();
        pacer.pictureFrame(wasPaced);
    }



    // ---- input ----

    private final TouchMoves touchMoves = new TouchMoves();

    // Keep sub-millisecond spacing where the OS exposes it, on the same uptime
    // clock as every other touch. A negative index selects the current sample.
    private static double touchTime(MotionEvent e, int history) {
        if (android.os.Build.VERSION.SDK_INT >= 34) {
            long ns = history < 0 ? e.getEventTimeNanos() : e.getHistoricalEventTimeNanos(history);
            return ns / 1_000_000.0;
        }
        return history < 0 ? e.getEventTime() : e.getHistoricalEventTime(history);
    }

    private static void sendTouch(int kind, int id, float x, float y, double time, TouchMoves.Stylus pen) {
        if (pen == null) Native.touch(kind, id, x, y, time);
        else Native.stylus(kind, id, x, y, time, pen.tool, pen.force, pen.maximum, pen.altitude, pen.azimuth, pen.flags);
    }

    // Read the source-specific ranges once per pen in this event. An absent axis returns
    // zero on Android, which is also a valid measurement. Never infer support from a value.
    private static InputDevice.MotionRange range(InputDevice device, int source, int axis) {
        InputDevice.MotionRange r = device == null ? null : device.getMotionRange(axis, source);
        return r != null && r.getRange() > 0 && Float.isFinite(r.getMax()) ? r : null;
    }

    // Snapshot on the UI thread before Android recycles the event. Only the action pointer
    // on a boundary, or each pointer with its own history on MOVE. No allocation for fingers.
    private static TouchMoves.Stylus[] pens(MotionEvent e, int first, int count, int h) {
        TouchMoves.Stylus[] samples = null;
        for (int p = first; p < first + count; p++) {
            int type = e.getToolType(p);
            if (type != MotionEvent.TOOL_TYPE_STYLUS && type != MotionEvent.TOOL_TYPE_ERASER) continue;
            if (samples == null) samples = new TouchMoves.Stylus[count * (h + 1)];
            int tool = type == MotionEvent.TOOL_TYPE_ERASER ? TouchMoves.Stylus.ERASER : TouchMoves.Stylus.TIP;
            InputDevice device = e.getDevice();
            int source = e.getSource();
            InputDevice.MotionRange pressure = range(device, source, MotionEvent.AXIS_PRESSURE);
            float max = pressure == null ? 0 : Math.max(0, pressure.getMax());
            boolean tilt = range(device, source, MotionEvent.AXIS_TILT) != null;
            boolean azimuth = range(device, source, MotionEvent.AXIS_ORIENTATION) != null;
            for (int k = 0; k <= h; k++) {
                float force = k == h ? e.getPressure(p) : e.getHistoricalPressure(p, k);
                float lean = !tilt ? 0 : k == h ? e.getAxisValue(MotionEvent.AXIS_TILT, p)
                        : e.getHistoricalAxisValue(MotionEvent.AXIS_TILT, p, k);
                float orientation = !azimuth ? 0 : k == h ? e.getOrientation(p) : e.getHistoricalOrientation(p, k);
                samples[(p - first) * (h + 1) + k] =
                        new TouchMoves.Stylus(tool, force, max, tilt, lean, azimuth, orientation);
            }
        }
        return samples;
    }

    @Override
    public boolean onTouchEvent(MotionEvent e) {
        // each finger by its pointer id (an index is only its place in this event): handed on as it comes, down, moved,
        // up or called off (pointer kinds 10-14, the id where a button goes), what they come to the app's to work out
        // (touches.mbt: two of them its, the first let go the second the first, one called off all of it)
        final int a = e.getActionMasked();
        final double t = touchTime(e, -1);
        switch (a) {
            case MotionEvent.ACTION_DOWN: {
                stopDrive(true);
                // (the display's highest from a finger going down: what it moves moves at it from its first frame)
                final boolean wasPaced = pacer.isPacedActive();
                pacer.touching = true;
                onApp(() -> {
                    pacer.sayRate(true);
                    boostOnTouch(wasPaced);
                });
                requestFocus();
                break;
            }
            case MotionEvent.ACTION_UP: Host.lifts++; pacer.touching = false; break;
            case MotionEvent.ACTION_CANCEL: pacer.touching = false; break;
            default: break;
        }
        switch (a) {
            case MotionEvent.ACTION_DOWN:
            case MotionEvent.ACTION_POINTER_DOWN:
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_POINTER_UP: {
                final int i = e.getActionIndex();
                final int id = e.getPointerId(i);
                final float x = e.getX(i) / density, y = e.getY(i) / density;
                final int phase = a == MotionEvent.ACTION_DOWN || a == MotionEvent.ACTION_POINTER_DOWN ? 10 : 12;
                touchMoves.seal();
                TouchMoves.Stylus[] samples = pens(e, i, 1, 0);
                TouchMoves.Stylus pen = samples == null ? null : samples[0];
                // A cancelled pen lift ends the gesture without committing a stroke.
                // Keep a rejected palm's pointer-up independent of a pen still writing.
                if (phase == 12 && pen != null && (e.getFlags() & MotionEvent.FLAG_CANCELED) != 0) {
                    toApp(() -> Native.touch(13, id, x, y, t));
                } else {
                    toApp(() -> sendTouch(phase, id, x, y, t, pen));
                }
                return true;
            }
            case MotionEvent.ACTION_CANCEL: {
                // (called off: each finger it had, all of it)
                final int n = e.getPointerCount();
                final int[] ids = new int[n];
                final float[] xs = new float[n], ys = new float[n];
                for (int p = 0; p < n; p++) {
                    ids[p] = e.getPointerId(p);
                    xs[p] = e.getX(p) / density;
                    ys[p] = e.getY(p) / density;
                }
                touchMoves.seal();
                toApp(() -> { for (int p = 0; p < n; p++) Native.touch(13, ids[p], xs[p], ys[p], t); });
                return true;
            }
            case MotionEvent.ACTION_MOVE: {
                // each finger's samples batched into the move (MotionEvent's history) and the event itself, each at its
                // own time (uptime ms, as Compose's PointerInputChange has them); consecutive moves queued before the
                // logic thread drains coalesce into one bucket, with each sample but the very last as 14 so what they
                // do is laid out once, as the last is taken (touches.mbt)
                final int n = e.getPointerCount(), h = e.getHistorySize();
                final int[] ids = new int[n];
                final float[] xs = new float[n * (h + 1)], ys = new float[n * (h + 1)];
                final double[] ts = new double[h + 1];
                for (int k = 0; k < h; k++) ts[k] = touchTime(e, k);
                ts[h] = t;
                for (int p = 0; p < n; p++) {
                    ids[p] = e.getPointerId(p);
                    for (int k = 0; k < h; k++) {
                        xs[p * (h + 1) + k] = e.getHistoricalX(p, k) / density;
                        ys[p * (h + 1) + k] = e.getHistoricalY(p, k) / density;
                    }
                    xs[p * (h + 1) + h] = e.getX(p) / density;
                    ys[p * (h + 1) + h] = e.getY(p) / density;
                }
                final TouchMoves.Bucket bucket = touchMoves.enqueue(ids, xs, ys, ts, n, h, pens(e, 0, n, h));
                if (bucket != null) {
                    toApp(() -> touchMoves.drain(bucket, MBView::sendTouch));
                }
                return true;
            }
            default: return true;
        }
    }

    /** What the clipboard holds, as words, into the focused field (a paste: KEYCODE_PASTE, the keyboard's menu). */
    // ── the floating text menu (Host.textMenu): the system's text toolbar over a field's words ──

    private android.view.ActionMode textMenu;
    private final android.graphics.Rect textMenuRect = new android.graphics.Rect();
    private int textMenuCan;
    /** IME causal epoch bound when textMenu was shown (0 for static text selections, non-zero for focused fields). */
    private int textMenuEpoch;
    /** The words of the app's own items in their order (Host.textMenuOwn), offered where textMenuCan says 64. */
    String[] textMenuOwn = new String[0];
    /** The app's own first item's id among the menu's (none of the system's android.R.id), the k-th this + k. */
    private static final int TEXT_MENU_OWN = 0x6d620001;

    void dismissStaleFieldTextMenu(int currentEpoch) {
        if (textMenu != null && textMenuEpoch != 0 && textMenuEpoch != currentEpoch) {
            textMenu.finish();
            textMenu = null;
            textMenuEpoch = 0;
        }
    }

    /** Shown over (x, y, w, h) in dp with what {@code can} offers, moved there when it is up; or put away. */
    void textMenu(boolean shown, double x, double y, double w, double h, int can, int targetEpoch) {
        if (!shown) {
            if (textMenu != null) textMenu.finish();
            textMenu = null;
            textMenuEpoch = 0;
            return;
        }
        textMenuRect.set((int) Math.floor(x * density), (int) Math.floor(y * density),
                (int) Math.ceil((x + w) * density), (int) Math.ceil((y + h) * density));
        textMenuCan = can;
        textMenuEpoch = targetEpoch;
        if (textMenu != null) {
            textMenu.invalidate();
            textMenu.invalidateContentRect();
            return;
        }
        textMenu = startActionMode(new android.view.ActionMode.Callback2() {
            private void items(android.view.Menu m) {
                m.clear();
                if ((textMenuCan & 1) != 0) m.add(0, android.R.id.cut, 0, android.R.string.cut);
                if ((textMenuCan & 2) != 0) m.add(0, android.R.id.copy, 1, android.R.string.copy);
                // nothing on the clipboard: no paste (as Compose's text toolbar offers it only then)
                if ((textMenuCan & 4) != 0 && clipHasText()) m.add(0, android.R.id.paste, 2, android.R.string.paste);
                if ((textMenuCan & 8) != 0) m.add(0, android.R.id.selectAll, 3, android.R.string.selectAll);
                // (the app's own after the system's, in their order: those that do not fit in the toolbar's overflow)
                if ((textMenuCan & 64) != 0) {
                    for (int k = 0; k < textMenuOwn.length; k++) {
                        if (!textMenuOwn[k].isEmpty()) m.add(0, TEXT_MENU_OWN + k, 4 + k, textMenuOwn[k]);
                    }
                }
            }

            @Override public boolean onCreateActionMode(android.view.ActionMode mode, android.view.Menu m) { items(m); return true; }

            @Override public boolean onPrepareActionMode(android.view.ActionMode mode, android.view.Menu m) { items(m); return true; }

            @Override public boolean onActionItemClicked(android.view.ActionMode mode, android.view.MenuItem item) {
                int id = item.getItemId();
                final int boundEpoch = textMenuEpoch;
                final int vgen = viewGen;
                if (boundEpoch == 0) {
                    // Static paragraph selection menu: route through text kind 13 so actions never bleed into a focused editor.
                    if (id == android.R.id.selectAll) toApp(() -> { if (Host.activeViewGen != vgen) return; Native.text(13, "", 12, 0); });
                    else if (id == android.R.id.copy) toApp(() -> { if (Host.activeViewGen != vgen) return; Native.text(13, "", 13, 0); });
                    else if (id >= TEXT_MENU_OWN && id < TEXT_MENU_OWN + 8) {
                        int k = id - TEXT_MENU_OWN;
                        toApp(() -> { if (Host.activeViewGen != vgen) return; Native.text(13, "", 60 + k, 0); });
                    }
                    mode.finish();
                    return true;
                }
                // as the input method's own (MBInput.performContextMenuAction): the keys and the paste the field takes
                if (id == android.R.id.paste) paste(boundEpoch, false);
                else if (id == android.R.id.selectAll) toApp(() -> { if (!ImeSession.allowsTextMenuAction(Host.activeViewGen, vgen, Host.appImeEpoch, boundEpoch)) return; Native.key(12, 0); });
                else if (id == android.R.id.copy) toApp(() -> { if (!ImeSession.allowsTextMenuAction(Host.activeViewGen, vgen, Host.appImeEpoch, boundEpoch)) return; Native.key(13, 0); });
                else if (id == android.R.id.cut) toApp(() -> { if (!ImeSession.allowsTextMenuAction(Host.activeViewGen, vgen, Host.appImeEpoch, boundEpoch)) return; typedNow(); Native.key(14, 0); });
                else if (id >= TEXT_MENU_OWN && id < TEXT_MENU_OWN + 8) {
                    int k = id - TEXT_MENU_OWN;
                    toApp(() -> { if (!ImeSession.allowsTextMenuAction(Host.activeViewGen, vgen, Host.appImeEpoch, boundEpoch)) return; typedNow(); Native.key(60 + k, 0); });
                }
                mode.finish();
                return true;
            }

            @Override public void onDestroyActionMode(android.view.ActionMode mode) {
                if (textMenu == mode) {
                    textMenu = null;
                    textMenuEpoch = 0;
                }
            }

            @Override public void onGetContentRect(android.view.ActionMode mode, android.view.View v, android.graphics.Rect out) {
                out.set(textMenuRect);
            }
        }, android.view.ActionMode.TYPE_FLOATING);
    }

    /** Whether the clipboard holds something to paste (ClipboardManager.hasPrimaryClip). */
    private boolean clipHasText() {
        android.content.ClipboardManager cm = (android.content.ClipboardManager)
                getContext().getSystemService(Context.CLIPBOARD_SERVICE);
        return cm != null && cm.hasPrimaryClip();
    }

    /** {@code plain}: as plain text, words alone. */
    void paste(boolean plain) {
        paste(Host.imeSession.mainSession, plain);
    }

    void paste(int targetEpoch, boolean plain) {
        final int vgen = this.viewGen;
        if (targetEpoch == 0 || vgen == 0 || vgen != Host.activeViewGen) return;
        android.content.ClipboardManager cm = (android.content.ClipboardManager)
                getContext().getSystemService(Context.CLIPBOARD_SERVICE);
        if (cm == null) return;
        android.content.ClipData clip = cm.getPrimaryClip();
        if (clip == null || clip.getItemCount() == 0) return;
        String html = clip.getItemAt(0).getHtmlText();
        if (ImeSession.pasteReadsHtml(Host.imeSession.mainImeAction, html != null && !html.isEmpty(), plain)) {
            // (the app's Ctrl+V, which reads the clipboard for its HTML and its words: hostapi clip_read)
            toApp(() -> {
                if (Host.appImeEpoch != targetEpoch || Host.activeViewGen != vgen) return;
                typedNow();
                tapNativeKey(1000 + 'v', 2);
            });
            return;
        }
        CharSequence t = clip.getItemAt(0).coerceToText(getContext());
        if (t == null || t.length() == 0) return;
        String s = t.toString();
        // (text kind 8: put in as typed, a step of its own to undo)
        toApp(() -> {
            if (Host.appImeEpoch != targetEpoch || Host.activeViewGen != vgen) return;
            typedNow();
            Native.text(8, s, 0, 0);
        });
    }

    /** Synthetic non-hardware key tap (soft keyboard / IME action): emit keydown paired with OUTSIDE_KEY_UP. */
    private static void tapNativeKey(int code, int mods) {
        Native.key(code, mods);
        Native.outside(Native.OUTSIDE_KEY_UP, code, mods);
    }

    /** A key with the focus a key catcher's: its named keys and shortcuts as keys, a character as
     * text; false for what is not the catcher's (Back). Pass trackHeld=true for hardware keyDown so
     * hardware onKeyUp pops the paired code, false for soft-keyboard InputConnection.sendKeyEvent. */
    boolean catchKey(KeyEvent e, boolean trackHeld) {
        if (e.getKeyCode() == KeyEvent.KEYCODE_BACK) return false;
        final int epoch = Host.imeSession.mainSession;
        final int vgen = this.viewGen;
        if (epoch == 0 || vgen == 0 || vgen != Host.activeViewGen) return false;
        int[] k = Device.catchKey(e);
        if (k != null) {
            if (trackHeld) heldKeys.put(e.getKeyCode(), k[0]);
            final boolean syntheticUp = !trackHeld;
            final int rep = (!syntheticUp && e.getRepeatCount() > 0) ? 262144 : 0;
            toApp(() -> {
                if (Host.appImeEpoch != epoch || Host.activeViewGen != vgen) return;
                if (FramePacer.typingKey(k[0])) typedNow();
                if (syntheticUp) tapNativeKey(k[0], k[1]);
                else Native.key(k[0], k[1] | rep);
            });
            return true;
        }
        int ch = e.getUnicodeChar();
        if (ch <= 0) return false;
        String s = new String(Character.toChars(ch));
        toApp(() -> {
            if (Host.appImeEpoch != epoch || Host.activeViewGen != vgen) return;
            typedNow();
            Native.text(0, s, 0, 0);
        });
        return true;
    }

    private static boolean isHardwareKey(int code, KeyEvent e) {
        return code != KeyEvent.KEYCODE_BACK
                && e.getDeviceId() != android.view.KeyCharacterMap.VIRTUAL_KEYBOARD
                && (e.getFlags() & KeyEvent.FLAG_SOFT_KEYBOARD) == 0;
    }

    /** The keys told down (tellPhysical), by their place, else by their code. */
    private final java.util.HashSet<Integer> physicalTold = new java.util.HashSet<>();

    /** A keyboard's keys before the input method has them, for a key catcher that asks for them as the keyboard has them
     * (Device.physical). What the input method sends of its own (a soft keyboard's keys) never comes here. */
    @Override
    public boolean dispatchKeyEventPreIme(KeyEvent e) {
        tellPhysical(e);
        return super.dispatchKeyEventPreIme(e);
    }

    private void tellPhysical(KeyEvent e) {
        final int action = e.getAction();
        final boolean down = action == KeyEvent.ACTION_DOWN;
        final int vgen = viewGen;
        if ((!down && action != KeyEvent.ACTION_UP) || !isHardwareKey(e.getKeyCode(), e) || vgen == 0) return;
        final int place = e.getScanCode() != 0 ? e.getScanCode() : 0x10000 | e.getKeyCode();
        if (down) {
            if (!Device.physical || !Host.imeSession.mainCatching || !Host.imeSession.mainActive) return;
            physicalTold.add(place);
        } else if (!physicalTold.remove(place)) {
            return;
        }
        final int[] k = Device.physicalKey(e);
        final CatchInput composer = catchInput;
        final int flags = (down ? Device.PHYS_DOWN : 0) | (down && e.getRepeatCount() > 0 ? Device.PHYS_REPEAT : 0)
                | (composer != null && !composer.isStale() && composer.composing ? Device.PHYS_COMPOSING : 0);
        toApp(() -> {
            if (Host.activeViewGen == vgen) Native.keyPhysical(flags, k[0], k[1], k[2], k[3], k[4]);
        });
    }

    @Override
    public boolean onKeyDown(int code, KeyEvent e) {
        final int rep = e.getRepeatCount() > 0 ? 262144 : 0;
        if (code == KeyEvent.KEYCODE_SPACE && !Host.imeSession.mainActive) {
            final int vgen = this.viewGen;
            final int mods = Device.keyMods(e);
            heldKeys.put(code, 1032);
            if (e.getRepeatCount() == 0) tellSpace(true);
            toApp(() -> {
                if (Host.activeViewGen == vgen) Native.key(1032, mods | rep);
            });
            return true;
        }
        final boolean hwKey = Host.imeSession.mainActive && isHardwareKey(code, e);
        if (Host.imeSession.mainCatching && Host.imeSession.mainActive && catchKey(e, true)) {
            if (hwKey) Host.hardwareKeyActive();
            return true;
        }
        if (code == KeyEvent.KEYCODE_PASTE || (code == KeyEvent.KEYCODE_V && e.isCtrlPressed())) {
            if (Host.imeSession.mainActive) {
                if (hwKey) Host.hardwareKeyActive();
                // (Ctrl+Shift+V: as plain text)
                paste(code == KeyEvent.KEYCODE_V && (e.isShiftPressed() || e.isAltPressed()));
            }
            return true;
        }
        final int vgen = this.viewGen;
        final int epoch = Host.imeSession.mainSession;
        final boolean targeted = Host.imeSession.mainActive && epoch != 0;
        int sk = shortcutKey(e);
        if (sk != 0) {
            if (hwKey) Host.hardwareKeyActive();
            heldKeys.put(code, sk);
            int mods = Device.keyMods(e);
            toApp(() -> {
                if (Host.activeViewGen != vgen) return;
                if (targeted && Host.appImeEpoch != epoch) return;
                if (FramePacer.typingKey(sk)) typedNow();
                Native.key(sk, mods | rep);
            });
            return true;
        }
        int mods = Device.keyMods(e);
        int k = (code == KeyEvent.KEYCODE_F10 && mods == 1) ? 51 : keyCode(code);
        if (k != 0) {
            if (hwKey) Host.hardwareKeyActive();
            heldKeys.put(code, k);
            toApp(() -> {
                if (Host.activeViewGen != vgen) return;
                if (targeted && Host.appImeEpoch != epoch) return;
                if (FramePacer.typingKey(k)) typedNow();
                Native.key(k, mods | rep);
            });
            return true;
        }
        int ch = e.getUnicodeChar();
        if (ch != 0 && Host.imeSession.mainActive) {
            if (hwKey) Host.hardwareKeyActive();
            if (epoch != 0 && vgen != 0 && vgen == Host.activeViewGen) {
                String s = new String(Character.toChars(ch));
                toApp(() -> {
                    if (Host.appImeEpoch != epoch || Host.activeViewGen != vgen) return;
                    typedNow();
                    Native.text(0, s, 0, 0);
                });
            }
            return true;
        }
        return super.onKeyDown(code, e);
    }

    /** Hardware keyCode -> exact framework key code dispatched to Native.key on key-down (paired for OUTSIDE_KEY_UP). */
    private final java.util.HashMap<Integer, Integer> heldKeys = new java.util.HashMap<>();

    @Override
    public boolean onKeyUp(int code, KeyEvent e) {
        if (code == KeyEvent.KEYCODE_SPACE) {
            tellSpace(false);
        }
        Integer recorded = heldKeys.remove(code);
        if (recorded != null) {
            tellKeyUpCode(recorded, Device.keyMods(e));
        }
        if (code == KeyEvent.KEYCODE_SPACE && !Host.imeSession.mainActive) return true;
        return super.onKeyUp(code, e);
    }

    private boolean reacquiringFocusForIme;

    @Override
    protected void onFocusChanged(boolean focused, int direction, android.graphics.Rect previous) {
        super.onFocusChanged(focused, direction, previous);
        if (!focused && !reacquiringFocusForIme) {
            tellSpace(false);
            releaseHeldKeys();
        }
    }

    /**
     * Cycles View focus so {@code ImeFocusController} re-marks this view as {@code mNextServedView}
     * when Android focus remained on {@code MBView} but {@code InputMethodManager} stopped serving it.
     */
    void reacquireFocusForIme() {
        if (!isFocused() || !hasWindowFocus()) return;
        reacquiringFocusForIme = true;
        try {
            clearFocus();
            requestFocus();
        } finally {
            reacquiringFocusForIme = false;
        }
    }

    private void tellSpace(boolean held) {
        final int vgen = viewGen;
        if (vgen == 0) return;
        toApp(() -> {
            if (Host.activeViewGen == vgen) Native.outside(Native.OUTSIDE_SPACE, 0, held ? 1 : 0);
        });
    }

    private void tellKeyUpCode(final int code, final int mods) {
        final int vgen = viewGen;
        if (vgen == 0 || code == 0) return;
        toApp(() -> {
            if (Host.activeViewGen == vgen) Native.outside(Native.OUTSIDE_KEY_UP, code, mods);
        });
    }

    private void releaseHeldKeys() {
        if (!physicalTold.isEmpty()) {
            physicalTold.clear();
            final int vgen = viewGen;
            toApp(() -> {
                if (Host.activeViewGen == vgen) Native.keyPhysical(Device.PHYS_ALL_UP, -1, 0, 0, 0, 0);
            });
        }
        if (heldKeys.isEmpty()) return;
        java.util.ArrayList<Integer> codes = new java.util.ArrayList<>(heldKeys.values());
        heldKeys.clear();
        for (int c : codes) {
            tellKeyUpCode(c, 0);
        }
    }

    /** A letter or digit with Ctrl or Meta held (a hardware keyboard's shortcut, which types no character): Ctrl+A, C
     * and X the field's select all, copy and cut (12, 13, 14, as Windows' host sends them), any other the app's or the
     * field's key as 1000 + the character (Ctrl+Z, Ctrl+Y to undo and do again, Ctrl+K); 0 for none. */
    static int shortcutKey(KeyEvent e) {
        if (!e.isCtrlPressed() && !e.isMetaPressed()) return 0;
        int k = e.getKeyCode();
        int ch;
        if (k >= KeyEvent.KEYCODE_A && k <= KeyEvent.KEYCODE_Z) ch = 'a' + (k - KeyEvent.KEYCODE_A);
        else if (k >= KeyEvent.KEYCODE_0 && k <= KeyEvent.KEYCODE_9) ch = '0' + (k - KeyEvent.KEYCODE_0);
        else return 0;
        if (e.isCtrlPressed()) {
            if (ch == 'a') return 12;
            if (ch == 'c') return 13;
            if (ch == 'x') return 14;
        }
        return 1000 + ch;
    }

    static int keyCode(int code) {
        switch (code) {
            case KeyEvent.KEYCODE_DEL: return 1;
            case KeyEvent.KEYCODE_FORWARD_DEL: return 2;
            case KeyEvent.KEYCODE_DPAD_LEFT: return 3;
            case KeyEvent.KEYCODE_DPAD_RIGHT: return 4;
            case KeyEvent.KEYCODE_DPAD_UP: return 5;
            case KeyEvent.KEYCODE_DPAD_DOWN: return 6;
            case KeyEvent.KEYCODE_ENTER:
            case KeyEvent.KEYCODE_NUMPAD_ENTER: return 7;
            case KeyEvent.KEYCODE_MOVE_HOME: return 8;
            case KeyEvent.KEYCODE_MOVE_END: return 9;
            // Forward hardware Menu key to app's View::on_menu (suppressed from legacy Android options menu).
            case KeyEvent.KEYCODE_MENU: return 54;
            default: return 0;
        }
    }

    @Override
    public boolean onCheckIsTextEditor() {
        return Host.imeSession.mainActive;
    }

    /** The field's input connection, the last made (null while a key catcher or nothing has focus). */
    MBInput input;
    /** The key catcher's input connection, the last made (null while an editor or nothing has focus). */
    CatchInput catchInput;

    void invalidateInputConnections() {
        if (input != null) {
            input.invalidate();
            input = null;
        }
        catchInput = null;
    }

    /** Whether what the input method was last given here still reaches the app. */
    boolean hasLiveInputConnection() {
        return Host.imeSession.mainCatching ? catchInput != null && !catchInput.isStale()
                : input != null && !input.isStale();
    }

    @Override
    public InputConnection onCreateInputConnection(EditorInfo out) {
        if (!Host.imeSession.mainActive || Host.imeSession.isAwaitingViewSync()) {
            invalidateInputConnections();
            return null;
        }
        if (Host.imeSession.mainCatching) {
            // a key catcher's: no text of its own, no suggestions, the keyboard's Enter a key
            out.inputType = InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS | InputType.TYPE_TEXT_FLAG_MULTI_LINE;
            out.imeOptions = EditorInfo.IME_FLAG_NO_EXTRACT_UI | EditorInfo.IME_FLAG_NO_FULLSCREEN | EditorInfo.IME_ACTION_NONE;
            out.initialSelStart = 0;
            out.initialSelEnd = 0;
            if (input != null) {
                input.invalidate();
                input = null;
            }
            catchInput = new CatchInput(this, Host.imeSession.mainSession, Host.imeSession.mainCatcherGen);
            Host.inputConnected();
            return catchInput;
        }
        catchInput = null;
        if (input != null) {
            if (!input.isStale()) {
                input.flushForReconnect(Host.imeSession);
            }
            input.invalidate();
            input = null;
        }
        int action = Host.imeSession.mainImeAction;
        // the keyboard for the kind of field (hostapi ime_action): a search's, an address's, a number's, a number
        // with a fraction's, a secret's, an email address's, words taken as typed; none, many lines and the field's
        // own Enter (ImeKinds)
        out.inputType = ImeKinds.inputType(action);
        out.imeOptions = ImeKinds.imeOptions(action);
        String initText = Host.imeSession.mainText;
        int initA = Math.max(0, Math.min(Host.imeSession.mainSelStart, initText.length()));
        int initB = Math.max(0, Math.min(Host.imeSession.mainSelEnd, initText.length()));
        out.initialSelStart = initA;
        out.initialSelEnd = initB;
        input = new MBInput(this, Host.imeSession.mainSession, initText, initA, initB);
        Host.inputConnected();
        return input;
    }

    /**
     * What an input method talks to while a key catcher has the focus: no text of its own; what it commits,
     * composes and deletes goes to the app as events, guarded by its causal session epoch and catcher generation.
     */
    static class CatchInput extends BaseInputConnection {
        final MBView view;
        final int sessionEpoch;
        final int catcherGen;
        final int viewGen;
        volatile boolean composing;
        /** What is being composed (shown at the caret, not yet committed). */
        volatile String composingText = "";
        private boolean closed;

        CatchInput(MBView v, int epoch, int gen) {
            super(v, false);
            view = v;
            sessionEpoch = epoch;
            catcherGen = gen;
            viewGen = v.viewGen;
        }

        boolean isStale() {
            return closed
                    || view != Host.view
                    || view.catchInput != this
                    || view.viewGen != Host.activeViewGen
                    || viewGen != Host.activeViewGen
                    || !Host.imeSession.mainActive
                    || !Host.imeSession.mainCatching
                    || Host.imeSession.mainSession != sessionEpoch
                    || Host.imeSession.mainCatcherGen != catcherGen;
        }

        @Override
        public void closeConnection() {
            super.closeConnection();
            closed = true;
            if (view.catchInput == this) view.catchInput = null;
        }

        @Override
        public boolean commitText(CharSequence text, int pos) {
            if (isStale()) return false;
            String s = text.toString();
            if (Host.imeLog()) Host.log("ime: commitText " + s);
            composing = false;
            composingText = "";
            final int epoch = this.sessionEpoch;
            final int vgen = this.viewGen;
            if (s.equals("\n")) {
                view.toApp(() -> {
                    if (Host.appImeEpoch != epoch || Host.activeViewGen != vgen) return;
                    view.typedNow();
                    tapNativeKey(7, 0);
                });
            } else {
                view.toApp(() -> {
                    if (Host.appImeEpoch != epoch || Host.activeViewGen != vgen) return;
                    view.typedNow();
                    Native.text(0, s, 0, 0);
                });
            }
            return true;
        }

        @Override
        public boolean setComposingText(CharSequence text, int pos) {
            if (isStale()) return false;
            String s = text.toString();
            if (Host.imeLog()) Host.log("ime: setComposingText " + s);
            composingText = s;
            composing = s.length() > 0;
            final int epoch = this.sessionEpoch;
            final int vgen = this.viewGen;
            view.toApp(() -> {
                if (Host.appImeEpoch != epoch || Host.activeViewGen != vgen) return;
                view.typedNow();
                Native.text(1, s, s.length(), 0);
            });
            return true;
        }

        @Override
        public boolean finishComposingText() {
            if (isStale()) return false;
            if (Host.imeLog()) Host.log("ime: finishComposingText (composing " + composing + ")");
            if (composing) {
                composing = false;
                composingText = "";
                final int epoch = this.sessionEpoch;
                final int vgen = this.viewGen;
                view.toApp(() -> {
                    if (Host.appImeEpoch != epoch || Host.activeViewGen != vgen) return;
                    view.typedNow();
                    Native.text(2, "", 0, 0);
                });
            }
            return true;
        }

        @Override
        public boolean setSelection(int start, int end) {
            if (isStale()) return false;
            final int epoch = this.sessionEpoch;
            final int vgen = this.viewGen;
            view.toApp(() -> {
                if (Host.appImeEpoch != epoch || Host.activeViewGen != vgen) return;
                view.typedNow();
                Native.text(3, "", start, end);
            });
            return true;
        }

        @Override
        public boolean deleteSurroundingText(int before, int after) {
            if (isStale()) return false;
            if (before > 0 || after > 0) {
                final int epoch = this.sessionEpoch;
                final int vgen = this.viewGen;
                view.toApp(() -> {
                    if (Host.appImeEpoch != epoch || Host.activeViewGen != vgen) return;
                    view.typedNow();
                    Native.text(4, "", before, after);
                });
            }
            return true;
        }

        @Override
        public boolean sendKeyEvent(KeyEvent e) {
            if (isStale()) return false;
            if (e.getAction() != KeyEvent.ACTION_DOWN) return true;
            if (Host.imeSession.mainCatching) {
                view.catchKey(e, false);
                return true;
            }
            if (e.getKeyCode() == KeyEvent.KEYCODE_PASTE) { view.paste(false); return true; }
            final int epoch = this.sessionEpoch;
            final int vgen = this.viewGen;
            int k = keyCode(e.getKeyCode());
            if (k == 0) k = shortcutKey(e);
            if (k != 0) {
                int kk = k, mods = Device.keyMods(e);
                view.toApp(() -> {
                    if (Host.appImeEpoch != epoch || Host.activeViewGen != vgen) return;
                    if (FramePacer.typingKey(kk)) view.typedNow();
                    Native.key(kk, mods);
                });
                return true;
            }
            int ch = e.getUnicodeChar();
            if (ch != 0) {
                String s = new String(Character.toChars(ch));
                view.toApp(() -> {
                    if (Host.appImeEpoch != epoch || Host.activeViewGen != vgen) return;
                    view.typedNow();
                    Native.text(0, s, 0, 0);
                });
            }
            return true;
        }

        @Override
        public boolean performContextMenuAction(int id) {
            if (isStale()) return false;
            if (id == android.R.id.paste || id == android.R.id.pasteAsPlainText) {
                view.paste(id == android.R.id.pasteAsPlainText);
                return true;
            }
            // a key catcher has no text of its own to select, copy or cut
            if (Host.imeSession.mainCatching) return false;
            final int epoch = this.sessionEpoch;
            final int vgen = this.viewGen;
            if (id == android.R.id.selectAll) view.toApp(() -> { if (Host.appImeEpoch != epoch || Host.activeViewGen != vgen) return; Native.key(12, 0); });
            else if (id == android.R.id.copy) view.toApp(() -> { if (Host.appImeEpoch != epoch || Host.activeViewGen != vgen) return; Native.key(13, 0); });
            else if (id == android.R.id.cut) view.toApp(() -> { if (Host.appImeEpoch != epoch || Host.activeViewGen != vgen) return; view.typedNow(); Native.key(14, 0); });
            return true;
        }

        @Override
        public boolean performEditorAction(int action) {
            if (isStale()) return false;
            finishComposingText();
            final int epoch = this.sessionEpoch;
            final int vgen = this.viewGen;
            view.toApp(() -> {
                if (Host.appImeEpoch != epoch || Host.activeViewGen != vgen) return;
                view.typedNow();
                tapNativeKey(7, 0);
            });
            return true;
        }

        @Override
        public CharSequence getTextBeforeCursor(int n, int flags) {
            return "";
        }

        @Override
        public CharSequence getTextAfterCursor(int n, int flags) {
            return "";
        }

        @Override
        public CharSequence getSelectedText(int flags) {
            return null;
        }
    }

    /**
     * What an input method talks to while a field has the focus: the field's words kept here as well, in an Editable
     * the input method's edits are made on at once, guarded by its causal edit epoch.
     */
    static final class MBInput extends BaseInputConnection {
        final MBView view;
        final int sessionEpoch;
        final int viewGen;
        final Editable ed;
        private boolean invalidated;
        /** What the app was last told, or last told this: the state it has (once it has taken what it was sent). */
        String saidText;
        int saidA, saidB, saidCs = -1, saidCe = -1;
        final ImeSession.EditTracker editTracker = new ImeSession.EditTracker();
        boolean suppressEditWatcher;

        MBInput(MBView v, int epoch, String initialText, int initialSelStart, int initialSelEnd) {
            super(v, true);
            view = v;
            sessionEpoch = epoch;
            viewGen = v.viewGen;
            String t = initialText == null ? "" : initialText;
            ed = Editable.Factory.getInstance().newEditable(t);
            ed.setSpan(new TextWatcher() {
                @Override
                public void beforeTextChanged(CharSequence s, int start, int count, int after) {}

                @Override
                public void onTextChanged(CharSequence s, int start, int before, int count) {
                    if (!suppressEditWatcher && !isStale()) {
                        String inserted = count > 0 ? s.subSequence(start, start + count).toString() : "";
                        editTracker.record(start, before, inserted);
                    }
                }

                @Override
                public void afterTextChanged(Editable s) {}
            }, 0, ed.length(), Spanned.SPAN_INCLUSIVE_INCLUSIVE);
            int a = Math.max(0, Math.min(initialSelStart, t.length()));
            int b = Math.max(0, Math.min(initialSelEnd, t.length()));
            Selection.setSelection(ed, a, b);
            saidText = t;
            saidA = a;
            saidB = b;
        }

        boolean isStale() {
            return invalidated
                    || view != Host.view
                    || view.input != this
                    || view.viewGen != Host.activeViewGen
                    || viewGen != Host.activeViewGen
                    || !Host.imeSession.mainActive
                    || Host.imeSession.mainCatching
                    || Host.imeSession.mainSession != sessionEpoch;
        }

        void invalidate() {
            invalidated = true;
            inputQueue.reset();
            editTracker.reset();
            suppressEditWatcher = true;
            try {
                removeComposingSpans(ed);
                ed.clear();
            } finally {
                suppressEditWatcher = false;
            }
            saidText = "";
            saidA = 0;
            saidB = 0;
            saidCs = -1;
            saidCe = -1;
        }

        @Override
        public void closeConnection() {
            super.closeConnection();
            if (!isStale()) flushForReconnect(Host.imeSession);
            invalidate();
            if (view.input == this) view.input = null;
        }

        boolean hasOpenBatchOrComposing() {
            if (isStale()) return false;
            int cs = getComposingSpanStart(ed), ce = getComposingSpanEnd(ed);
            return inputQueue.batchDepth() > 0 || (cs >= 0 && ce > cs);
        }

        void flushForReconnect(ImeSession session) {
            if (isStale()) return;
            int cs = getComposingSpanStart(ed), ce = getComposingSpanEnd(ed);
            boolean hasComposing = cs >= 0 && ce > cs;
            if (inputQueue.batchDepth() > 0 || hasComposing) {
                if (hasComposing) removeComposingSpans(ed);
                inputQueue.clearBatchDepth();
                edited();
            }
            String t = ed.toString();
            int a = Selection.getSelectionStart(ed), b = Selection.getSelectionEnd(ed);
            session.recordLocalEdit(sessionEpoch, t, a, b);
        }

        @Override
        public Editable getEditable() {
            if (isStale()) return Editable.Factory.getInstance().newEditable("");
            return ed;
        }

        @Override
        public boolean beginBatchEdit() {
            if (isStale()) return false;
            inputQueue.beginBatch();
            return true;
        }

        @Override
        public boolean endBatchEdit() {
            if (isStale()) return false;
            boolean stillInBatch = inputQueue.endBatch();
            if (!stillInBatch) edited();
            return stillInBatch;
        }

        final ImeSession.InputQueue inputQueue = new ImeSession.InputQueue();
        final ImeSession.InputQueue.Sink inputSink = new ImeSession.InputQueue.Sink() {
            @Override
            public void sendState(String t, int a, int b, int cs, int ce) {
                sendStateWithOps(t, a, b, cs, ce, null);
            }

            @Override
            public void sendStateWithOps(String t, int a, int b, int cs, int ce, ImeSession.EditOp[] ops) {
                final int epoch = MBInput.this.sessionEpoch;
                final int vgen = MBInput.this.viewGen;
                Host.imeSession.recordLocalEdit(epoch, t, a, b);
                final int seq = ++Host.imeSent;
                final int fa = a, fb = b, fcs = cs, fce = ce;
                final ImeSession.EditOp[] fOps = ops;
                if (Host.imeLog()) Host.log("ime: edited " + a + "," + b + " composing " + cs + "," + ce + " (" + t.length() + ")");
                view.toApp(() -> {
                    Host.imeTaken = seq;
                    if (Host.appImeEpoch != epoch || Host.activeViewGen != vgen) return;
                    view.typedNow();
                    if (fOps != null) {
                        for (int i = 0; i < fOps.length; i++) {
                            Native.text(14, fOps[i].replacement, fOps[i].start, fOps[i].end);
                        }
                    }
                    Native.text(6, "", fcs, fce);
                    Native.text(5, t, fa, fb);
                });
                imm().updateSelection(view, a, b, cs, ce);
            }

            @Override
            public void sendKey(int keyCode, int mods) {
                final int epoch = MBInput.this.sessionEpoch;
                final int vgen = MBInput.this.viewGen;
                final int fk = keyCode, fm = mods;
                view.toApp(() -> {
                    if (Host.appImeEpoch != epoch || Host.activeViewGen != vgen) return;
                    if (FramePacer.typingKey(fk)) view.typedNow();
                    Native.key(fk, fm);
                });
            }

            @Override
            public void sendDeleteAround(int before, int after) {
                final int epoch = MBInput.this.sessionEpoch;
                final int vgen = MBInput.this.viewGen;
                final int fb = before, fa = after;
                view.toApp(() -> {
                    if (Host.appImeEpoch != epoch || Host.activeViewGen != vgen) return;
                    view.typedNow();
                    Native.text(4, "", fb, fa);
                });
            }
        };

        /** The field's state after the input method's edits, to the app and to the input method, when it changed. */
        void edited() {
            if (isStale() || inputQueue.batchDepth() > 0) return;
            String t = ed.toString();
            int a = Selection.getSelectionStart(ed), b = Selection.getSelectionEnd(ed);
            int cs = getComposingSpanStart(ed), ce = getComposingSpanEnd(ed);
            if (cs > ce) { int x = cs; cs = ce; ce = x; }
            ImeSession.EditOp[] ops = editTracker.snapshot();
            editTracker.reset();
            boolean changed = (ops != null && ops.length > 0)
                    || !(t.equals(saidText) && a == saidA && b == saidB && cs == saidCs && ce == saidCe);
            if (changed) {
                saidText = t;
                saidA = a;
                saidB = b;
                saidCs = cs;
                saidCe = ce;
            }
            inputQueue.flush(changed, t, a, b, cs, ce, ops, inputSink);
        }

        InputMethodManager imm() {
            return (InputMethodManager) view.getContext().getSystemService(Context.INPUT_METHOD_SERVICE);
        }

        boolean matchesAppState(String text, int a, int b) {
            return ImeSession.matchesAppState(saidText, saidA, saidB, saidCs, saidCe, text, a, b);
        }

        boolean acceptAppEdit(String text, int a, int b) {
            if (isStale() || matchesAppState(text, a, b)) return false;
            inputQueue.clearPendingDeletes();
            editTracker.reset();
            suppressEditWatcher = true;
            try {
                removeComposingSpans(ed);
                ed.replace(0, ed.length(), text);
            } finally {
                suppressEditWatcher = false;
            }
            int n = text.length();
            Selection.setSelection(ed, Math.max(0, Math.min(a, n)), Math.max(0, Math.min(b, n)));
            saidText = text;
            saidA = Selection.getSelectionStart(ed);
            saidB = Selection.getSelectionEnd(ed);
            saidCs = -1;
            saidCe = -1;
            return true;
        }

        @Override
        public boolean commitText(CharSequence text, int pos) {
            if (isStale()) return false;
            if (Host.imeLog()) Host.log("ime: commitText " + text);
            if (text.toString().equals("\n")) {
                // Enter: the field's to decide (a new line, or sent), strictly after what is composed is committed
                finishComposingText();
                if (!isStale()) inputQueue.emitOrQueueKey(7, 0, inputSink);
                return true;
            }
            return super.commitText(text, pos);
        }

        @Override
        public boolean setComposingText(CharSequence text, int pos) {
            if (isStale()) return false;
            if (Host.imeLog()) Host.log("ime: setComposingText " + text);
            return super.setComposingText(text, pos);
        }

        @Override
        public boolean finishComposingText() {
            if (isStale()) return false;
            if (Host.imeLog()) Host.log("ime: finishComposingText");
            boolean r = super.finishComposingText();
            edited();
            return r;
        }

        @Override
        public boolean setComposingRegion(int start, int end) {
            if (isStale()) return false;
            boolean r = super.setComposingRegion(start, end);
            edited();
            return r;
        }

        @Override
        public boolean setSelection(int start, int end) {
            if (isStale()) return false;
            boolean r = super.setSelection(start, end);
            edited();
            return r;
        }

        @Override
        public boolean deleteSurroundingText(int before, int after) {
            if (isStale()) return false;
            int a = Selection.getSelectionStart(ed), b = Selection.getSelectionEnd(ed);
            int len = ed.length();
            int remBefore = ImeSession.boundaryDeleteBefore(a, b, before);
            int remAfter = ImeSession.boundaryDeleteAfter(a, b, len, after);
            boolean r = super.deleteSurroundingText(before, after);
            edited();
            if (!isStale()) inputQueue.emitOrQueueDeleteAround(remBefore, remAfter, inputSink);
            return r;
        }

        @Override
        public boolean deleteSurroundingTextInCodePoints(int before, int after) {
            if (isStale()) return false;
            int a = Selection.getSelectionStart(ed), b = Selection.getSelectionEnd(ed);
            int len = ed.length();
            int remBefore = ImeSession.boundaryDeleteBefore(a, b, before);
            int remAfter = ImeSession.boundaryDeleteAfter(a, b, len, after);
            boolean r = super.deleteSurroundingTextInCodePoints(before, after);
            edited();
            if (!isStale()) inputQueue.emitOrQueueDeleteAround(remBefore, remAfter, inputSink);
            return r;
        }

        /** Backspace (`back`) or Delete sent as a key by the input method: made here, as a TextView makes it. */
        void deleteKey(boolean back) {
            if (isStale()) return;
            int a = Selection.getSelectionStart(ed), b = Selection.getSelectionEnd(ed);
            int boundaryKey = ImeSession.boundaryDeleteKeyCode(back, a, b, ed.length());
            removeComposingSpans(ed);
            if (boundaryKey != 0) {
                edited();
                if (!isStale()) inputQueue.emitOrQueueKey(boundaryKey, 0, inputSink);
                return;
            }
            if (a > b) { int x = a; a = b; b = x; }
            if (a == b) {
                // a grapheme cluster (an emoji of several code points, a letter and its marks)
                BreakIterator g = BreakIterator.getCharacterInstance();
                g.setText(ed.toString());
                if (back) {
                    if (a == 0) { edited(); return; }
                    a = g.preceding(a);
                } else {
                    if (b >= ed.length()) { edited(); return; }
                    b = g.following(b);
                }
            }
            ed.delete(a, b);
            Selection.setSelection(ed, a);
            edited();
        }

        @Override
        public boolean sendKeyEvent(KeyEvent e) {
            if (isStale()) return false;
            if (e.getAction() != KeyEvent.ACTION_DOWN) return true;
            if (e.getKeyCode() == KeyEvent.KEYCODE_PASTE) { view.paste(false); return true; }
            if ((e.getKeyCode() == KeyEvent.KEYCODE_DEL || e.getKeyCode() == KeyEvent.KEYCODE_FORWARD_DEL)
                    && !e.isShiftPressed() && !e.isCtrlPressed() && !e.isAltPressed()) {
                deleteKey(e.getKeyCode() == KeyEvent.KEYCODE_DEL);
                return true;
            }
            int k = keyCode(e.getKeyCode());
            if (k != 0) {
                int mods = Device.keyMods(e);
                inputQueue.emitOrQueueKey(k, mods, inputSink);
                return true;
            }
            int ch = e.getUnicodeChar();
            if (ch != 0) super.commitText(new String(Character.toChars(ch)), 1);
            return true;
        }

        @Override
        public boolean performContextMenuAction(int id) {
            if (isStale()) return false;
            final int epoch = this.sessionEpoch;
            final int vgen = this.viewGen;
            if (id == android.R.id.paste || id == android.R.id.pasteAsPlainText) view.paste(id == android.R.id.pasteAsPlainText);
            else if (id == android.R.id.selectAll) view.toApp(() -> { if (Host.appImeEpoch != epoch || Host.activeViewGen != vgen) return; Native.key(12, 0); });
            else if (id == android.R.id.copy) view.toApp(() -> { if (Host.appImeEpoch != epoch || Host.activeViewGen != vgen) return; Native.key(13, 0); });
            else if (id == android.R.id.cut) view.toApp(() -> { if (Host.appImeEpoch != epoch || Host.activeViewGen != vgen) return; view.typedNow(); Native.key(14, 0); });
            return true;
        }

        @Override
        public boolean performEditorAction(int action) {
            if (isStale()) return false;
            finishComposingText();
            if (!isStale()) inputQueue.emitOrQueueKey(7, 0, inputSink);
            return true;
        }

        @Override
        public CharSequence getTextBeforeCursor(int n, int flags) {
            if (isStale()) return "";
            return super.getTextBeforeCursor(n, flags);
        }

        @Override
        public CharSequence getTextAfterCursor(int n, int flags) {
            if (isStale()) return "";
            return super.getTextAfterCursor(n, flags);
        }

        @Override
        public CharSequence getSelectedText(int flags) {
            if (isStale()) return null;
            return super.getSelectedText(flags);
        }

        @Override
        public ExtractedText getExtractedText(ExtractedTextRequest req, int flags) {
            if (isStale()) return null;
            ExtractedText x = new ExtractedText();
            x.text = ed.toString();
            x.startOffset = 0;
            x.partialStartOffset = -1;
            x.partialEndOffset = -1;
            x.selectionStart = Selection.getSelectionStart(ed);
            x.selectionEnd = Selection.getSelectionEnd(ed);
            x.flags = 0;
            return x;
        }
    }
}
