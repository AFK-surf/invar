package dev.invar;

/**
 * libinvar_android.so: the app (built from Pion), its runtime and the C side of the host. What calls into the app (start, frame, the
 * input, what it is told) runs on the app's thread (MBView's: the GL thread's with MBView.ONE); what draws, on the GL
 * thread.
 */
public final class Native {
    private Native() {}

    static {
        System.loadLibrary("invar_android");
    }

    static native void start();
    /** The app on a thread of its own, the frames handed over to the GL thread (MBView, before start). */
    static native void twoThreads();
    /** Directory for cached GLES program binaries (GL thread, before surfaceCreated). */
    static native void setShaderCacheDir(String path);

    /** The surface gone (UI thread, MBView.surfaceDestroyed): GLES programs being made ahead stop till the next frame. */
    static native void surfaceGone();
    /** Drawing set up in the GL context now current; whether one was set up before (its textures lost). */
    static native boolean surfaceCreated();
    static native void resize(int w, int h);
    /** A frame at `now`, the one before it `late` ms late to the screen (@hostapi.frame_late). */
    static native boolean frame(float w, float h, float scale, double now, double late);
    /** The last frame drawn again as it was presented, the native views' pictures as they are now (android_host.c). */
    static native void redraw(int viewGen);
    /** The frame the app made handed over (its thread, under MBView's lock): whether it made one. */
    static native boolean publish();
    /** Whether the last published frame carried at least one queued 3D operation (under MBView's lock). */
    static native boolean lastPublishedHad3d();
    /** Current GL context generation for the queued layer/3D ops (GL thread, after contextMade). */
    static native long glCtxGen();
    /** Advances the logic thread's stamped context generation after resetting old-context handles. */
    static native void appCtxGen(long gen);
    /**
     * Whether the frame the app made shows nothing new (its thread, under MBView's lock: frame_mail.h fm_quiet): said to
     * differ nowhere, as the one handed over before, nothing waiting, the surface showing the frame kept whole, no
     * adaptive glass easing.
     */
    static native boolean quiet();
    /** The frame the app made let go, not handed over (its thread, under MBView's lock): nothing drawn, no swap. */
    static native void dropMade();
    /**
     * The frame handed over taken pending glyph upload (GL thread, under MBView's lock): to be drawn ({@code shown}), or only
     * read back (MBView.glSync: the next frame drawn whole); whether there was one.
     */
    static native boolean take(boolean shown);
    /** The frame handed over let go undrawn (under MBView's lock: made before the GL context it would be drawn in). */
    static native void dropPending();
    /** The frame taken drawn (GL thread). Pass zero when it must also service a redraw. */
    static native void draw(int viewGen);
    /** Discard an invalid frame and, for a window swap, redraw the previous frame or clear a new surface. */
    static native void atlasFallback(boolean took);
    /** Whether the host is currently drawing a slide's frames alone on the GL thread (@hostapi.self_drive). */
    static native boolean driveActive();
    /** Ends host self-drive immediately (unconditional lifecycle/input stop; safe from any thread). */
    static native void driveStop();
    /** Generation-scoped stop: only stops native self-drive if {@code expectedGen} is still active. */
    static native void driveStopGen(long expectedGen);
    /** Count of frames drawn alone by the host since start (diagnostics/tests). */
    static native long driveFrames();
    /**
     * Draws one self-driven frame on the GL thread for {@code expectedGen} at {@code atMs}.
     * Returns 1 if drawn, 0 if ended/OOM (wake app), or -1 if {@code expectedGen} is stale (ignored).
     */
    static native int drawDrive(long expectedGen, double atMs, int viewGen);
    /** Right after the surface's swap (GL thread, the context current): a frame timed by stage has its swap stage ended. */
    static native void gpuStagesSwapped();

    /** Whether the frame drawn last was timed by stage (GL thread, after drawing it). */
    static native boolean gpuStagesTimedLast();
    /** Whether adaptive liquid glass is still settling temporally on the GL thread. */
    static native boolean adaptiveSettling();
    /** Polls pending adaptive readback fences on the GL thread without drawing or swapping; returns whether still settling. */
    static native boolean pollAdaptiveSettling();
    /** What drawing holds beyond its frames given back (GL thread, its context current: MBView.trim). */
    static native void trim();
    /** GL thread, after drawing. Reads and clears sticky flags without a GL query:
     * 1 for GL_OUT_OF_MEMORY, 2 for glass unavailable after retry and equivalent fallbacks.
     * JNI also sets 4 (FramePacer.SolidWake.STARTED) only when a new 15-second window opens.
     * This bit schedules the app frames for entry and expiry. It carries no error information. */
    static native int takeGpuError();
    /** The GL thread took up {@code job}: first of all it does for it, before the frame and uploads that go ahead of it. */
    static native void glSyncBegan(long job);
    /** The app's thread still waits for a synchronous GL job ({@link GlSyncCoordinator}): said to the system's log. */
    static native void glSyncStillWaiting();
    /**
     * Runs a queued synchronous GL job (GL thread: MBView.glSyncJob) without releasing its native
     * handle yet; {@link #glSyncFinish(long, boolean)} runs after commit/abort arbitration.
     */
    static native void glSyncRun(long job, boolean rejected);
    /**
     * Releases the GL thread's reference on {@code job}. When {@code undo} is true (explicit abort
     * won after GL work began), deletes any GL resource created by that job while context is current.
     */
    static native void glSyncFinish(long job, boolean undo);
    static native void pointer(int kind, float x, float y, double time);
    /** A touch screen's finger (kind 10 down, 11 moved, 12 up, 13 called off), by its pointer id, at its own time. */
    static native void touch(int kind, int id, float x, float y, double time);
    static native void stylus(int kind, int id, float x, float y, double time, int tool,
                              float force, float maximum, double altitude, double azimuth, int flags);
    static native void key(int code, int mods);
    /** A keyboard's key as the keyboard has it (Device.physicalKey): flags Device.PHYS_*. */
    static native void keyPhysical(int flags, int scan, int code, int mods, int plain, int typed);
    static native void text(int kind, String s, int a, int b);
    static native void back(int kind, float x, float progress, int edge);
    static native void appState(int state);
    /** Over another app (OverActivity) or not: what the app does not paint is left clear (android_host.c present). */
    static native void overOther(boolean on);
    /** Thermal cause mask (Host.thermal, main thread): glass drawn solid (android_host.c). */
    static native void thermal(int cause);
    static native void thermalDiag(int flags, float peakRate);
    static native void displayModeDiag(float hz, boolean changed);
    static native void surfaceRateDiag(float rate);
    /**
     * The screen's rounded corners where the view reaches them (MainActivity: WindowCorners), in dp, in the corner rule's
     * order: top left, top right, bottom right, bottom left (@hostapi.display_corner_at). A frame asked for where any changed.
     */
    static native void windowCorners(double tl, double tr, double br, double bl);
    /** Whether a screen reader is active (A11y): cached in C atomic so mb_host_a11y_on needs no JNI per frame. */
    static native void a11yEnabled(boolean enabled);
    /** A message for the app's next frame on `channel` (post.h's mb_post: any thread): its JSON's UTF-8. */
    public static native void postBytes(String channel, byte[] json);
    /** A message with optional binary payload for the app's next frame on `channel` (post.h's mb_post: any thread). */
    static native void postBytesWithData(String channel, byte[] json, byte[] data);
    /** A browser session's end (WebAuth): the URL it came back to, or why not (one of the two null). */
    static native void webAuthBack(long seq, String url, String error);

    /** `json` posted as UTF-8 (Java's own encoding of a String into JNI is modified UTF-8, which an emoji is not). */
    public static void post(String channel, String json) {
        if (channel == null || json == null) return;
        postBytes(channel, json.getBytes(java.nio.charset.StandardCharsets.UTF_8));
    }

    /**
     * Runs {@code task} on the app's single {@code invar-logic} thread (starting it if no view has opened yet).
     * Headless Android entry points (push wake, JobService, BroadcastReceiver) that enter {@code invar_main} before any
     * Activity exists must run here so single-thread-owned runtime globals are initialized on the same thread that
     * {@code Native.start()} later uses when a view opens. Executes inline synchronously if the caller is already on
     * {@code invar-logic}; ignores {@code null} and is a no-op if a view already locked the process into single-thread
     * {@code ONE} mode.
     */
    public static void runOnLogic(Runnable task) {
        MBView.runOnLogic(task);
    }

    /** `json` posted as UTF-8 alongside optional binary `data`. */
    static void postWithData(String channel, String json, byte[] data) {
        if (channel == null || json == null) return;
        postBytesWithData(channel, json.getBytes(java.nio.charset.StandardCharsets.UTF_8), data);
    }
    static native int atlasTexture();
    static native boolean atlasPrepareUpload(boolean colour, int x, int y, int w, int h);
    /** GL thread. Check before writing pixels, consume when the failed batch ends. */
    static native boolean atlasLowered(boolean consume);
    /** App thread. Invalidate glyph placements at the start of a replacement layout. */
    static native void atlasRetry();

    static native int colourAtlasTexture();

    /** (GL thread) The atlas (colour glyphs' or the words') made {@code n} pages: false where there was no memory. */
    static native boolean atlasPages(boolean colour, int n);

    /** (GL thread) How many pages the atlas (colour glyphs' or the words') has: a glyph on a page past them not put. */
    static native int atlasPagesHave(boolean colour);

    /** (GL thread) Active page side in texels of the atlas texture array (may step down below 4096 on constrained GPUs). */
    static native int atlasSide(boolean colour);

    /** (The app's thread) A GL context made anew: its atlases one page each, as what is put from now on says. */
    static native void atlasReset();
    static native boolean snapshot(String path);
    /**
     * Image `id` uploaded as `tex` (0: not decoded) with `mips` mipmap levels, GL thread: ImageMips.DONE_KEPT,
     * DONE_GONE (freed meanwhile: not told) or DONE_FAILED (no room to keep it, `tex` let go: told as failed).
     */
    static native int imageDone(int id, int tex, int mips, int w, int h);
    /** Image `id` decoded, its upload queued for the GL thread: on the log with INVAR_IMAGE_LOG=1 (any thread). */
    static native void imageQueued(int id);
    /** How many GL contexts lost the images' textures so far (GL thread). */
    static native int imagesContext();
    /** Image `id`'s upload told to the app (its thread). */
    static native void imageTold(int id, boolean ok, int w, int h, int ow, int oh);
    /** Every image's upload to be told again (the app's thread: a new context). */
    static native void imagesUntold();
    /** Image `id` freed: its texture let go (GL thread). */
    static native void imageGone(int id);
    /** What the host did for the app is done (android_host.c's mb_host_set_outside): on the app's thread. */
    static native void outside(int kind, int id, int state);

    // The kinds of what the host does for the app (src/ui/hostcall.mbt's outside_*, named as there).
    static final int OUTSIDE_IMAGE = 1, OUTSIDE_VIEW = 2, OUTSIDE_PICK = 3, OUTSIDE_GALLERY = 4, OUTSIDE_MARKS = 5,
            OUTSIDE_GRAB = 6, OUTSIDE_UPDATE = 7, OUTSIDE_CLIP = 9, OUTSIDE_NATIVE = 10, OUTSIDE_POSTED = 11,
            OUTSIDE_STREAMED = 12, OUTSIDE_STOOD = 13, OUTSIDE_AUTOFILL = 16, OUTSIDE_SPACE = 18,
            OUTSIDE_KEY_UP = 19, OUTSIDE_MIC = 20, OUTSIDE_TILT = 21, OUTSIDE_LAYER_LOST = 27,
            OUTSIDE_GPU3D_FAILED = 30;

    /** Feeds captured mono PCM-16 samples into the native microphone DSP snapshot for session `gen`. */
    static native void micPcm(short[] samples, int count, int sampleRate, int gen);

    /** Reports an asynchronous microphone state transition for session `gen`. */
    static native void micState(int state, int gen);

    /** Feeds a device tilt orientation sample (radians) for session `gen`. */
    static native void tiltSample(double pitch, double roll, double yaw, int gen);

    /** Reports an asynchronous device tilt sensor state transition for session `gen`. */
    static native void tiltState(int state, int gen);

    /** Something posted since (Host.posted, on the app's thread): the app told, or a frame asked for (android_host.c). */
    static native void posted();

    /** `outside` told on the app's thread, between frames, from any thread here (and a frame asked for). */
    static void tell(int kind, int id, int state) {
        MBView v = Host.view;
        if (v != null) v.toApp(() -> outside(kind, id, state));
        Host.requestFrame();
    }
    /** A run to a declared moment (MBView: Host.shotAt): the app's clock is its frames' (mb_host_now). */
    static native void ownClock();
    /** How many of the app's asks of the host are not answered yet, as its last frame said (mb_host_frame_awaiting). */
    static native int awaiting();
    /** The frame the next swap presents (GL thread), its timestamps kept from now on; -1 where the system says none. */
    static native long latencyFrame();
    /** What the system says of frame `id` (PresentTracker.Times): GPU done, latched, composited, shown; 0: nothing. */
    static native int latencyTimes(long id, long[] out);
}
