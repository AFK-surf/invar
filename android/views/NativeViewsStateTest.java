package dev.invar;

import android.graphics.Rect;
import android.graphics.SurfaceTexture;
import android.hardware.HardwareBuffer;
import android.media.Image;
import android.media.ImageReader;
import android.opengl.GLES30;
import android.os.Build;
import android.view.Choreographer;
import android.view.Surface;
import java.nio.ByteBuffer;
import java.util.ArrayDeque;
import java.util.Deque;

/**
 * State-machine and callback tests for the real {@link NativeViews.Picture} ImageReader lifecycle
 * using minimal Android/host stubs (android/views/stubs). Run by scripts/check-android-host.sh.
 */
public final class NativeViewsStateTest {
    private static native void nativeReset();
    private static native void nativeSetForcedImport(long val);
    private static native int nativeBoundTex(int id);
    private static native float nativePartTop(int id);
    private static native int nativeLiveEgl();
    private static native int nativeImportCalls();
    private static native int nativeDestroyCalls();
    private static native int nativeTexCalls();

    static {
        String lib = System.getProperty("invar.views.test.lib");
        if (lib != null && !lib.isEmpty()) System.load(lib);
        else System.loadLibrary("invar_views_test");
    }

    private static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what);
    }

    private static void resetAll() {
        for (NativeViews.NView v : NativeViews.views.values()) {
            v.closed = true;
            if (v.picture != null) {
                v.picture.suppress();
                v.picture.drop();
            }
        }
        NativeViews.views.clear();
        NativeViews.Picture.readerBlitLost();
        Native.contexts++;
        GLES30.reset();
        GLES30.currentContext = Native.contexts;
        GLES30.clearContextHandles();
        Host.reset();
        MBView.reset();
        Streams.reset();
        ImageReader.reset();
        Image.resetCounters();
        HardwareBuffer.resetCounters();
        Choreographer.getInstance().clear();
        Build.VERSION.SDK_INT = 36;
        nativeReset();
        NativeViews.latch();
        Host.main.drain();
        MBView.drainRetire();
        Choreographer.getInstance().drain();
        // Reset counters after draining any prior test leftovers.
        GLES30.reset();
        Host.reset();
        MBView.reset();
        Streams.reset();
        ImageReader.reset();
        Image.resetCounters();
        HardwareBuffer.resetCounters();
        Surface.resetCounters();
        Choreographer.getInstance().clear();
        nativeReset();
    }

    private static void checkNoLeaks(String label) {
        check(nativeLiveEgl() == 0, label + ": leaked EGLImage=" + nativeLiveEgl());
        check(Image.openCount.get() == Image.closeCount.get(),
                label + ": leaked Image open=" + Image.openCount.get() + " close=" + Image.closeCount.get());
        check(HardwareBuffer.openCount.get() == HardwareBuffer.closeCount.get(),
                label + ": leaked HB open=" + HardwareBuffer.openCount.get()
                        + " close=" + HardwareBuffer.closeCount.get());
        check(ImageReader.openCount == ImageReader.closeCount,
                label + ": leaked ImageReader open=" + ImageReader.openCount + " close=" + ImageReader.closeCount);
        check(Surface.createdCount == Surface.releasedCount,
                label + ": leaked Surface created=" + Surface.createdCount + " released=" + Surface.releasedCount);
        check(GLES30.liveSyncCount() == 0, label + ": leaked sync=" + GLES30.liveSyncCount());
        check(GLES30.wrongCtxOps == 0, label + ": wrong-context GL ops=" + GLES30.wrongCtxOps);
    }

    private static Image gpuImage(int w, int h, long ts) {
        return new Image(w, h, new Rect(0, 0, w, h), ts, new HardwareBuffer(w * 1000 + h), null);
    }

    private static Image cpuImage(int w, int h, long ts) {
        ByteBuffer buf = ByteBuffer.allocateDirect(w * h * 4);
        Image.Plane[] planes = {new Image.Plane(buf, w * 4, 4)};
        return new Image(w, h, new Rect(0, 0, w, h), ts, null, planes);
    }

    private static NativeViews.NView openPage(int id) {
        NativeViews.NView v = new NativeViews.NView(id, 2);
        v.picture = new NativeViews.Picture(id, null, true);
        NativeViews.views.put(id, v);
        return v;
    }

    private static void testFenceTimeoutRetainsAndUsesPictureFrame() {
        resetAll();
        NativeViews.NView v = openPage(1);
        v.picture.ensureReader(100, 80);
        ImageReader r = ImageReader.created.get(0);
        r.enqueue(gpuImage(100, 80, 10L));
        check(NativeViews.latch(), "initial frame latched");
        int firstTex = nativeBoundTex(1);
        check(firstTex > 0, "initial texture bound");

        // Second frame waits on first frame's fence -> timeout keeps pending Image/HB/sync and calls pictureFrame().
        r.enqueue(gpuImage(100, 80, 20L));
        Host.requestFrameCount = 0;
        MBView.pictureFrameCount = 0;
        GLES30.queueWaitStatus(GLES30.GL_TIMEOUT_EXPIRED); // pollPending()
        GLES30.queueWaitStatus(GLES30.GL_TIMEOUT_EXPIRED); // blocking wait in latchImageReader()
        int closesBefore = Image.closeCount.get();
        int hbClosesBefore = HardwareBuffer.closeCount.get();
        int syncDeletesBefore = GLES30.deleteSyncCalls;
        check(!NativeViews.latch(), "timeout skips replacing onscreen frame");
        check(Image.closeCount.get() == closesBefore, "timeout retains pending Image");
        check(HardwareBuffer.closeCount.get() == hbClosesBefore, "timeout retains pending HardwareBuffer");
        check(GLES30.deleteSyncCalls == syncDeletesBefore, "timeout retains pending sync");
        check(MBView.pictureFrameCount > 0, "timeout schedules GL redraw via MBView.pictureFrame()");
        check(Host.requestFrameCount == 0, "timeout must not wake app frame via Host.requestFrame()");
        check(nativeBoundTex(1) == firstTex, "onscreen texture unchanged during timeout");
        check(GLES30.blockingWaitCalls == 1,
                "one latch() performs at most one blocking wait after timeout (got " + GLES30.blockingWaitCalls + ")");
        check(GLES30.waitCalls == 2,
                "timeout latch performed poll + single blocking wait (got " + GLES30.waitCalls + ")");

        // Once the fence signals, the next latch() releases the first frame and publishes the second.
        v.picture.armSayAfter(15L);
        GLES30.defaultWaitStatus = GLES30.GL_CONDITION_SATISFIED;
        check(NativeViews.latch(), "second frame latched once fence signaled");
        Host.main.drain();
        Choreographer.getInstance().drain();
        Choreographer.getInstance().drain();
        check(Host.logs.contains("VIEWDRAWN 1"), "VIEWDRAWN emitted after delayed fence clears");

        v.closed = true;
        NativeViews.views.remove(1);
        v.picture.drop();
        v.picture.letGo();
        NativeViews.latch();
        MBView.drainRetire();
        checkNoLeaks("fenceTimeout");
    }

    private static void testFenceZeroAndWaitErrorCallFinish() {
        resetAll();
        NativeViews.NView v = openPage(2);
        v.picture.ensureReader(64, 64);
        ImageReader r = ImageReader.created.get(0);

        // glFenceSync returning 0 triggers immediate glFinish() before returning the frame.
        GLES30.fenceReturnZero = true;
        r.enqueue(gpuImage(64, 64, 1L));
        check(NativeViews.latch(), "fenceZero frame latched");
        check(GLES30.finishCount == 1, "glFenceSync == 0 calls glFinish()");
        check(Image.closeCount.get() == 1 && HardwareBuffer.closeCount.get() == 1,
                "fenceZero closes frame only after glFinish()");

        // Valid fence returning GL_WAIT_FAILED triggers glFinish() before deleteSync + close.
        GLES30.fenceReturnZero = false;
        r.enqueue(gpuImage(64, 64, 2L));
        check(NativeViews.latch(), "fenced frame latched");
        r.enqueue(gpuImage(64, 64, 3L));
        GLES30.queueWaitStatus(GLES30.GL_WAIT_FAILED);
        check(NativeViews.latch(), "waitFailed releases and latches next frame");
        check(GLES30.finishCount == 2, "GL_WAIT_FAILED calls glFinish()");

        // Unexpected status also triggers glFinish().
        r.enqueue(gpuImage(64, 64, 4L));
        GLES30.queueWaitStatus(0x7777);
        check(NativeViews.latch(), "unexpected status releases and latches next frame");
        check(GLES30.finishCount == 3, "unexpected fence status calls glFinish()");

        v.closed = true;
        NativeViews.views.remove(2);
        v.picture.drop();
        v.picture.letGo();
        NativeViews.latch();
        MBView.drainRetire();
        checkNoLeaks("fenceZeroAndWaitError");
    }

    private static void testCloseBeforeContextLostSkipsStaleGlOps() {
        resetAll();
        NativeViews.NView v1 = openPage(1);
        v1.picture.ensureReader(80, 60);
        ImageReader.created.get(0).enqueue(gpuImage(80, 60, 1L));
        check(NativeViews.latch(), "v1 latched in ctx 0");
        check(GLES30.liveSyncCount() == 1, "v1 holds pending fence in ctx 0");

        // Close v1 without retiring yet, then lose context and open v2 which reuses texture IDs in ctx 1.
        v1.closed = true;
        NativeViews.views.remove(1);
        v1.picture.drop();
        v1.picture.letGo();

        Native.contexts++;
        GLES30.currentContext = Native.contexts;
        GLES30.clearContextHandles();
        NativeViews.lost();

        NativeViews.NView v2 = openPage(2);
        v2.picture.ensureReader(80, 60);
        ImageReader.created.get(1).enqueue(gpuImage(80, 60, 2L));
        check(NativeViews.latch(), "v2 latched and v1 retired in ctx 1");
        int v2Tex = nativeBoundTex(2);
        check(v2Tex > 0 && GLES30.hasLiveTexture(v2Tex), "v2 live texture in ctx 1 untouched by v1 retire");
        MBView.drainRetire();
        check(GLES30.hasLiveTexture(v2Tex), "v2 live texture untouched after v1 drop retire");
        check(GLES30.wrongCtxOps == 0, "no stale handle operated on ctx 1");

        v2.closed = true;
        NativeViews.views.remove(2);
        v2.picture.drop();
        v2.picture.letGo();
        NativeViews.latch();
        MBView.drainRetire();
        checkNoLeaks("closeBeforeContextLost");
    }

    private static void testSuppressUsesPictureFrameAndClearsOnIdle() {
        resetAll();
        NativeViews.NView v = openPage(3);
        v.picture.ensureReader(90, 90);
        ImageReader.created.get(0).enqueue(gpuImage(90, 90, 1L));
        check(NativeViews.latch(), "frame latched before suppress");
        check(nativeBoundTex(3) > 0, "texture bound before suppress");

        Host.requestFrameCount = 0;
        MBView.pictureFrameCount = 0;
        v.picture.armSayAfter(1L);
        v.picture.suppress();
        check(MBView.pictureFrameCount > 0, "suppress schedules GL redraw via MBView.pictureFrame()");
        check(Host.requestFrameCount == 0, "suppress must not rely on Host.requestFrame()");
        check(NativeViews.latch(), "latch clears suppressed view on idle");
        check(nativeBoundTex(3) == 0, "suppressed view texture unbound");
        check(GLES30.liveTextureCountForCurrentCtx() == 0, "suppressed view deleted GL textures");
        Host.main.drain();
        Choreographer.getInstance().drain();
        Choreographer.getInstance().drain();
        check(Host.logs.isEmpty(), "suppressed view emits no VIEWDRAWN");
        checkNoLeaks("suppress");
    }

    private static void testDropDoesNotBlankBeforeRetire() {
        resetAll();
        NativeViews.NView v = openPage(4);
        v.picture.ensureReader(90, 60);
        ImageReader r = ImageReader.created.get(0);
        r.enqueue(gpuImage(90, 60, 1L));
        check(NativeViews.latch(), "frame latched before drop");
        int tex = nativeBoundTex(4);
        check(tex > 0, "onscreen texture present before drop");

        v.closed = true;
        v.picture.drop();
        // Before drop()'s retire runs, latch() must not blank the onscreen frame.
        NativeViews.latch();
        check(nativeBoundTex(4) == tex, "drop() keeps onscreen frame until retire runs");
        check(GLES30.hasLiveTexture(tex), "drop() keeps GL texture until retire runs");

        v.picture.letGo();
        NativeViews.latch();
        MBView.drainRetire();
        check(nativeBoundTex(4) == 0, "drop() unbinds texture when retire runs");
        checkNoLeaks("dropNoBlank");
    }

    private static void testContinuousResizePreservesFrames() {
        resetAll();
        NativeViews.NView v = openPage(5);
        int shown = 0;
        for (int i = 1; i <= 30; i++) {
            int h = 100 + i * 10;
            v.picture.ensureReader(100, h);
            ImageReader r = ImageReader.created.get(ImageReader.created.size() - 1);
            r.enqueue(gpuImage(100, h, i));
            // Simulate traversal replacing the reader before GL latches the just-drawn frame.
            v.picture.ensureReader(100, h + 10);
            if (NativeViews.latch()) shown++;
        }
        check(shown >= 25, "continuous resize showed " + shown + "/30 frames (want >= 25)");
        v.closed = true;
        NativeViews.views.remove(5);
        v.picture.drop();
        v.picture.letGo();
        NativeViews.latch();
        MBView.drainRetire();
        checkNoLeaks("continuousResize");
    }

    private static void testIncompleteFboPreservesOnscreenTex() {
        resetAll();
        NativeViews.NView v = openPage(6);
        v.picture.ensureReader(100, 80);
        ImageReader r1 = ImageReader.created.get(0);
        v.picture.drawn(1L, new float[] {0.0f, 0.5f});
        r1.enqueue(gpuImage(100, 80, 10L));
        check(NativeViews.latch(), "initial frame latched");
        int oldTex = nativeBoundTex(6);
        check(oldTex > 0, "old texture bound");

        // Incomplete FBO on resize must not clobber onscreen oldTex.
        v.picture.ensureReader(120, 80);
        ImageReader r2 = ImageReader.created.get(1);
        GLES30.fbStatusOverride = GLES30.GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT;
        r2.enqueue(gpuImage(120, 80, 20L));
        NativeViews.latch();
        check(nativeBoundTex(6) == oldTex && GLES30.hasLiveTexture(oldTex),
                "incomplete FBO preserves onscreen texture");
        check(GLES30.liveTextureCountForCurrentCtx() == 2,
                "incomplete FBO deleted temporary target texture (live="
                        + GLES30.liveTextureCountForCurrentCtx() + ")");
        check(v.picture.cpuFallback, "failed EGL blit requests CPU fallback");

        v.closed = true;
        NativeViews.views.remove(6);
        v.picture.drop();
        v.picture.letGo();
        NativeViews.latch();
        MBView.drainRetire();
        checkNoLeaks("incompleteFbo");
    }

    private static void testSameSizeMidBlitResizeKeepsPartSynced() {
        resetAll();
        NativeViews.NView v = openPage(8);
        v.picture.ensureReader(100, 80);
        ImageReader r1 = ImageReader.created.get(0);
        v.picture.drawn(1L, new float[] {0.0f, 0.5f});
        r1.enqueue(gpuImage(100, 80, 10L));
        check(NativeViews.latch(), "initial frame latched");
        int oldTex = nativeBoundTex(8);
        check(oldTex > 0, "old texture bound");

        // Same-size mid-blit resize mutates oldTex in place: part() must update to match the pixels written.
        v.picture.drawn(25L, new float[] {0.5f, 0.5f});
        GLES30.onDraw = () -> v.picture.ensureReader(100, 120);
        r1.enqueue(gpuImage(100, 80, 30L));
        check(NativeViews.latch(), "same-size mid-blit resize published updated frame metadata");
        check(GLES30.drawCalls == 2, "mid-blit hook ran on the second EGL blit");
        check(nativeBoundTex(8) == oldTex, "same-size blit reused onscreen texture");
        check(Math.abs(nativePartTop(8) - 0.5f) < 1e-6f,
                "same-size mid-blit resize synced part top (got " + nativePartTop(8) + ")");

        v.closed = true;
        NativeViews.views.remove(8);
        v.picture.drop();
        v.picture.letGo();
        NativeViews.latch();
        MBView.drainRetire();
        checkNoLeaks("sameSizePart");
    }

    private static void testImageReaderRuntimeExceptionFallback() {
        resetAll();
        NativeViews.NView v = openPage(7);
        ImageReader.failUsageNewInstance = new UnsupportedOperationException("usage unsupported");
        check(v.picture.ensureReader(64, 64) != null, "usage RuntimeException falls back to default factory");
        check(ImageReader.created.size() == 1 && ImageReader.created.get(0).usedDefaultFactory,
                "fallback used 4-arg ImageReader.newInstance");
        check(v.picture.cpuFallback, "fallback sets cpuFallback");

        // CPU plane path works cleanly with the fallback reader.
        ImageReader.created.get(0).enqueue(cpuImage(64, 64, 1L));
        check(NativeViews.latch(), "CPU fallback frame uploaded");
        check(GLES30.uploadCalls == 1 && nativeImportCalls() == 0, "CPU reader uploads planes without EGLImage");

        // Both factories failing returns null cleanly.
        ImageReader.failDefaultNewInstance = new IllegalStateException("no bufferqueue");
        check(v.picture.ensureReader(80, 80) == null, "both factories failing returns null");

        v.closed = true;
        NativeViews.views.remove(7);
        v.picture.drop();
        v.picture.letGo();
        NativeViews.latch();
        MBView.drainRetire();
        checkNoLeaks("runtimeExceptionFallback");
    }

    private static int getIntField(Object obj, String name) {
        try {
            java.lang.reflect.Field f = obj.getClass().getDeclaredField(name);
            f.setAccessible(true);
            return f.getInt(obj);
        } catch (ReflectiveOperationException e) {
            throw new RuntimeException(e);
        }
    }

    private static long getLongField(Object obj, String name) {
        try {
            java.lang.reflect.Field f = obj.getClass().getDeclaredField(name);
            f.setAccessible(true);
            return f.getLong(obj);
        } catch (ReflectiveOperationException e) {
            throw new RuntimeException(e);
        }
    }

    private static void testStaleRetiredReaderNeverOverwritesNewerShownFrame() {
        resetAll();
        NativeViews.NView a = openPage(1);
        NativeViews.NView b = openPage(2);
        a.picture.ensureReader(100, 80);
        b.picture.ensureReader(100, 80);
        ImageReader a1 = ImageReader.created.get(0);
        ImageReader b1 = ImageReader.created.get(1);
        a1.enqueue(gpuImage(100, 80, 1L));
        b1.enqueue(gpuImage(100, 80, 2L));
        check(NativeViews.latch(), "initial frames for pages 1 and 2 latched");

        a.picture.ensureReader(100, 90);
        b.picture.ensureReader(100, 90);
        ImageReader a2 = ImageReader.created.get(2);
        ImageReader b2 = ImageReader.created.get(3);
        a2.enqueue(gpuImage(100, 90, 3L));
        b2.enqueue(gpuImage(100, 90, 4L));

        // While GL blits page 1, main resizes page 2 to 100x100 (retiring unlatched b2) and draws b3.
        final boolean[] hooked = {false};
        GLES30.onDraw = () -> {
            hooked[0] = true;
            b.picture.ensureReader(100, 100);
            ImageReader b3 = ImageReader.created.get(ImageReader.created.size() - 1);
            b3.enqueue(gpuImage(100, 100, 5L));
        };
        for (int i = 0; i < 6; i++) {
            NativeViews.latch();
            Host.main.drain();
            Choreographer.getInstance().drain();
        }
        check(hooked[0], "mid-blit resize hook ran while latching page 1");
        check(getIntField(b.picture, "texH") == 100 && getLongField(b.picture, "stamp") == 5L,
                "stale retired slot overwrote newer shown frame: h="
                        + getIntField(b.picture, "texH") + " stamp=" + getLongField(b.picture, "stamp"));

        a.closed = true;
        b.closed = true;
        NativeViews.views.clear();
        a.picture.drop();
        b.picture.drop();
        a.picture.letGo();
        b.picture.letGo();
        NativeViews.latch();
        MBView.drainRetire();
        checkNoLeaks("staleRetiredReader");
    }

    private static void testSameSlotUnlatchedFrameKeptOnResize() {
        resetAll();
        NativeViews.NView v = openPage(9);
        v.picture.ensureReader(100, 80);
        ImageReader r1 = ImageReader.created.get(0);
        r1.enqueue(gpuImage(100, 80, 10L));
        check(NativeViews.latch(), "first frame shown on slot 1");

        // Second frame arrives on the same slot (seq == shownSeq), then slot 2 replaces it with no frame yet.
        r1.enqueue(gpuImage(100, 80, 20L));
        v.picture.ensureReader(100, 120);
        check(NativeViews.latch(), "unlatched frame from slot with seq == shownSeq still shown");
        check(getLongField(v.picture, "stamp") == 20L,
                "expected stamp 20 from same-slot unlatched frame, got " + getLongField(v.picture, "stamp"));

        v.closed = true;
        NativeViews.views.remove(9);
        v.picture.drop();
        v.picture.letGo();
        NativeViews.latch();
        MBView.drainRetire();
        checkNoLeaks("sameSlotUnlatched");
    }

    private static void testOneModeDropTerminatesAndQueuesBeforeWake() {
        resetAll();
        NativeViews.NView v = openPage(10);
        v.picture.ensureReader(64, 64);
        ImageReader.created.get(0).enqueue(gpuImage(64, 64, 1L));
        check(NativeViews.latch(), "initial frame latched before ONE-mode drop");

        // Emulate MBView.ONE: toRetire delivers directly to GL event queue without advancing latchGen.
        Deque<Runnable> glEvents = new ArrayDeque<>();
        final int[] retireSizeAtWake = {-1};
        MBView.sink = glEvents::addLast;
        Host.onRequest = () -> retireSizeAtWake[0] = glEvents.size();
        GLES30.queueWaitStatus(GLES30.GL_TIMEOUT_EXPIRED);
        GLES30.defaultWaitStatus = GLES30.GL_CONDITION_SATISFIED;

        NativeViews.views.remove(10);
        v.closed = true;
        v.picture.drop();
        v.picture.letGo();

        int ran = 0;
        while (!glEvents.isEmpty() && ran < 1000) {
            glEvents.pollFirst().run();
            ran++;
        }
        check(glEvents.isEmpty() && ran < 20,
                "MBView.ONE drop() spun instead of terminating (ran=" + ran + " remaining=" + glEvents.size() + ")");
        check(retireSizeAtWake[0] > 0,
                "drop() must enqueue retry via MBView.toRetire() before calling Host.requestFrame()");
        check(GLES30.waitCalls >= 2, "drop() retried glClientWaitSync instead of skipping on latchGen");
        MBView.sink = null;
        Host.onRequest = null;
        NativeViews.latch();
        checkNoLeaks("oneModeDrop");
    }

    private static void testApi26And28StayOnSurfaceTextureGpuPath() {
        for (int sdk : new int[] {26, 28}) {
            resetAll();
            Build.VERSION.SDK_INT = sdk;
            boolean useIr = NativeViews.Picture.usesImageReader(2, sdk);
            check(!useIr, "API " + sdk + " Page must keep SurfaceTexture path");
            NativeViews.NView v = new NativeViews.NView(11, 2);
            v.picture = new NativeViews.Picture(11, null, useIr);
            v.picture.make();
            v.picture.w = 100;
            v.picture.h = 80;
            NativeViews.views.put(11, v);
            for (int i = 0; i < 10; i++) {
                v.picture.arrived.incrementAndGet();
                check(NativeViews.latch(), "API " + sdk + " SurfaceTexture frame " + i + " latched");
            }
            check(Streams.blitFrameCalls == 10, "API " + sdk + " used GPU blitFrame 10 times (got "
                    + Streams.blitFrameCalls + ")");
            check(ImageReader.openCount == 0, "API " + sdk + " created no ImageReader");
            check(GLES30.uploadCalls == 0, "API " + sdk + " performed zero CPU glTexSubImage2D uploads");

            // Refused Browser on API 26/28 must also unbind cleanly on suppress().
            v.picture.suppress();
            check(NativeViews.latch(), "API " + sdk + " suppressed SurfaceTexture cleared");
            check(nativeBoundTex(11) == 0, "API " + sdk + " suppressed SurfaceTexture unbound");

            v.closed = true;
            NativeViews.views.remove(11);
            v.picture.drop();
            v.picture.letGo();
            NativeViews.latch();
            MBView.drainRetire();
            check(GLES30.wrongCtxOps == 0 && ImageReader.openCount == 0,
                    "API " + sdk + " cleanup clean");
            checkNoLeaks("api" + sdk + "SurfaceTexture");
        }
        for (int sdk : new int[] {29, 36}) {
            resetAll();
            Build.VERSION.SDK_INT = sdk;
            boolean useIr = NativeViews.Picture.usesImageReader(2, sdk);
            check(useIr, "API " + sdk + " Page must use ImageReader path");
            NativeViews.NView v = new NativeViews.NView(12, 2);
            v.picture = new NativeViews.Picture(12, null, useIr);
            NativeViews.views.put(12, v);
            v.picture.ensureReader(100, 80);
            ImageReader r = ImageReader.created.get(0);
            for (int i = 1; i <= 10; i++) {
                r.enqueue(gpuImage(100, 80, i));
                check(NativeViews.latch(), "API " + sdk + " ImageReader frame " + i + " latched");
            }
            check(GLES30.drawCalls == 10, "API " + sdk + " used EGLImage GPU blit 10 times (got "
                    + GLES30.drawCalls + ")");
            check(GLES30.uploadCalls == 0 && Streams.blitFrameCalls == 0,
                    "API " + sdk + " performed zero CPU uploads and zero SurfaceTexture blits");
            v.closed = true;
            NativeViews.views.remove(12);
            v.picture.drop();
            v.picture.letGo();
            NativeViews.latch();
            MBView.drainRetire();
            checkNoLeaks("api" + sdk + "GpuPath");
        }
    }

    static void checkSuppressedRefuseLatchLostClose(int sdk) {
        resetAll();
        Build.VERSION.SDK_INT = sdk;
        boolean useIr = NativeViews.Picture.usesImageReader(2, sdk);
        check(useIr == (sdk >= 29), "API " + sdk + " backend routing");
        NativeViews.NView v = new NativeViews.NView(20, 2);
        v.picture = new NativeViews.Picture(20, null, useIr);
        if (useIr) v.picture.ensureReader(100, 80);
        else v.picture.make();
        SurfaceTexture st1 = useIr ? null : v.picture.st;
        NativeViews.views.put(20, v);

        v.picture.suppress();
        check(useIr ? v.picture.surface == null : v.picture.surface != null,
                "API " + sdk + " suppress preserves SurfaceTexture surface ownership");
        NativeViews.latch();
        Host.main.drain();

        Native.contexts++;
        GLES30.currentContext = Native.contexts;
        GLES30.clearContextHandles();
        NativeViews.lost();
        Host.main.drain();
        SurfaceTexture st2 = useIr ? null : v.picture.st;
        NativeViews.latch();
        if (!useIr) {
            check(st1 != null && st1.isReleased(), "API " + sdk + " old SurfaceTexture released on lost()");
        }

        v.closed = true;
        NativeViews.views.remove(20);
        v.picture.drop();
        v.picture.letGo();
        NativeViews.latch();
        Host.main.drain();
        MBView.drainRetire();
        if (!useIr) {
            check(st2 != null && st2.isReleased(), "API " + sdk + " new SurfaceTexture released on close");
            check(Surface.createdCount == 2 && Surface.releasedCount == 2,
                    "API " + sdk + " lost+close Surface balance created=" + Surface.createdCount
                            + " released=" + Surface.releasedCount);
        } else {
            check(Surface.createdCount == 1 && Surface.releasedCount == 1,
                    "API " + sdk + " lost+close ImageReader Surface balance created=" + Surface.createdCount
                            + " released=" + Surface.releasedCount);
        }
        check(nativeBoundTex(20) == 0, "API " + sdk + " suppressed view texture unbound");
        check(Host.logs.isEmpty(), "API " + sdk + " suppressed view emits no VIEWDRAWN");
        checkNoLeaks("suppressedRefuseLatchLostClose_api" + sdk);
    }

    static void checkSuppressedRefuseClose(int sdk) {
        resetAll();
        Build.VERSION.SDK_INT = sdk;
        boolean useIr = NativeViews.Picture.usesImageReader(2, sdk);
        check(useIr == (sdk >= 29), "API " + sdk + " backend routing");
        NativeViews.NView v = new NativeViews.NView(21, 2);
        v.picture = new NativeViews.Picture(21, null, useIr);
        if (useIr) v.picture.ensureReader(100, 80);
        else v.picture.make();
        SurfaceTexture st1 = useIr ? null : v.picture.st;
        NativeViews.views.put(21, v);

        v.picture.suppress();
        check(useIr ? v.picture.surface == null : v.picture.surface != null,
                "API " + sdk + " suppress preserves SurfaceTexture surface ownership");

        v.closed = true;
        NativeViews.views.remove(21);
        v.picture.drop();
        v.picture.letGo();
        NativeViews.latch();
        Host.main.drain();
        MBView.drainRetire();
        if (!useIr) {
            check(st1 != null && st1.isReleased(), "API " + sdk + " SurfaceTexture released on close");
        }
        check(Surface.createdCount == 1 && Surface.releasedCount == 1,
                "API " + sdk + " refuse+close Surface balance created=" + Surface.createdCount
                        + " released=" + Surface.releasedCount);
        check(nativeBoundTex(21) == 0, "API " + sdk + " suppressed view texture unbound");
        check(Host.logs.isEmpty(), "API " + sdk + " suppressed view emits no VIEWDRAWN");
        checkNoLeaks("suppressedRefuseClose_api" + sdk);
    }

    private static void testSuppressedRefuseLatchLostClose() {
        for (int sdk : new int[] {24, 26, 28, 29, 36}) {
            checkSuppressedRefuseLatchLostClose(sdk);
        }
    }

    private static void testSuppressedRefuseClose() {
        for (int sdk : new int[] {24, 26, 28, 29, 36}) {
            checkSuppressedRefuseClose(sdk);
        }
    }

    static void checkReaderSurfaceReleasedOnMainBeforeLatch() {
        resetAll();
        NativeViews.NView v = openPage(30);

        // Path 1: ensureReader() rapid resize A -> B -> C releases old Surfaces on main before latch().
        v.picture.ensureReader(100, 80);
        ImageReader rA = ImageReader.created.get(0);
        Surface sA = rA.getSurface();
        rA.enqueue(gpuImage(100, 80, 10L));
        v.picture.ensureReader(120, 90);
        ImageReader rB = ImageReader.created.get(1);
        Surface sB = rB.getSurface();
        check(!sA.isValid(), "ensureReader A->B releases sA before latch()");
        check(sB.isValid(), "ensureReader A->B keeps active sB valid");
        check(Surface.createdCount == 2 && Surface.releasedCount == 1,
                "ensureReader A->B Surface counts created=" + Surface.createdCount
                        + " released=" + Surface.releasedCount);

        rB.enqueue(gpuImage(120, 90, 20L));
        v.picture.ensureReader(140, 100);
        ImageReader rC = ImageReader.created.get(2);
        Surface sC = rC.getSurface();
        check(!sA.isValid() && !sB.isValid(), "ensureReader B->C releases sB before latch()");
        check(sC.isValid(), "ensureReader B->C keeps active sC valid");
        check(Surface.createdCount == 3 && Surface.releasedCount == 2,
                "ensureReader B->C Surface counts created=" + Surface.createdCount
                        + " released=" + Surface.releasedCount);

        // GL thread can still latch queued buffer from rB (keepForFrame == true) after sB was released on main.
        check(NativeViews.latch(), "queued frame on retired rB latches after sB released on main");
        check(getLongField(v.picture, "stamp") == 20L,
                "expected stamp 20 from retired rB, got " + getLongField(v.picture, "stamp"));
        check(rA.isClosed() && !rB.isClosed() && !rC.isClosed(),
                "rA closed, rB retained for active pending fence, rC still open");

        // Keep rC pending on an active GL fence while retiring it via ensureReader() C -> D.
        rC.enqueue(gpuImage(140, 100, 30L));
        check(NativeViews.latch(), "rC frame 30 latched with pending fence");
        check(rB.isClosed(), "rB closed once rC replaced its pending fence");
        GLES30.queueWaitStatus(GLES30.GL_TIMEOUT_EXPIRED); // doneReaders releasePending()
        v.picture.ensureReader(160, 120);
        ImageReader rD = ImageReader.created.get(3);
        Surface sD = rD.getSurface();
        check(!sC.isValid() && sD.isValid(), "ensureReader C->D releases sC before latch() even with pending fence");
        check(Surface.createdCount == 4 && Surface.releasedCount == 3,
                "ensureReader C->D Surface counts created=" + Surface.createdCount
                        + " released=" + Surface.releasedCount);
        NativeViews.latch();
        check(!rC.isClosed(), "rC reader stays open while pending GL fence has not signaled");
        check(Surface.releasedCount == 3, "timeout retry keeps exact Surface release count");

        GLES30.defaultWaitStatus = GLES30.GL_CONDITION_SATISFIED;
        NativeViews.latch();
        check(rC.isClosed(), "rC reader closes once pending GL fence signals");
        check(Surface.releasedCount == 3, "rC reader.close() after main release is idempotent");

        // Path 2: suppress() releases active Surface on main before latch().
        v.picture.suppress();
        check(!sD.isValid(), "suppress() releases sD before latch()");
        check(Surface.createdCount == 4 && Surface.releasedCount == 4,
                "suppress() Surface counts created=" + Surface.createdCount
                        + " released=" + Surface.releasedCount);
        NativeViews.latch();
        check(rD.isClosed(), "rD closed after suppress() latch()");
        check(Surface.createdCount == 4 && Surface.releasedCount == 4,
                "suppress() latch() close is idempotent");
        v.closed = true;
        NativeViews.views.remove(30);
        v.picture.drop();
        v.picture.letGo();
        NativeViews.latch();
        MBView.drainRetire();
        checkNoLeaks("retireOnMain_ensureAndSuppress");

        // Path 3: letGo() releases active Surface on main before latch().
        resetAll();
        NativeViews.NView v2 = openPage(31);
        v2.picture.ensureReader(90, 90);
        ImageReader rE = ImageReader.created.get(0);
        Surface sE = rE.getSurface();
        v2.closed = true;
        NativeViews.views.remove(31);
        v2.picture.drop();
        v2.picture.letGo();
        check(!sE.isValid(), "letGo() releases sE before latch()");
        check(Surface.createdCount == 1 && Surface.releasedCount == 1,
                "letGo() Surface counts before latch created=" + Surface.createdCount
                        + " released=" + Surface.releasedCount);
        NativeViews.latch();
        MBView.drainRetire();
        check(rE.isClosed(), "rE closed after letGo() latch()");
        checkNoLeaks("retireOnMain_letGo");
    }

    private static void testReaderSurfaceReleasedOnMainBeforeLatch() {
        checkReaderSurfaceReleasedOnMainBeforeLatch();
    }

    private static void testCpuUploadStagesIntoReusableBuffer() {
        resetAll();
        NativeViews.NView v = openPage(40);
        v.picture.cpuFallback = true;
        v.picture.ensureReader(2, 2);
        ImageReader r = ImageReader.created.get(0);

        ByteBuffer raw1 = ByteBuffer.allocateDirect(16);
        for (int i = 0; i < 16; i++) raw1.put(i, (byte) (i + 1));
        Image img1 = new Image(2, 2, new Rect(0, 0, 2, 2), 10L, null, new Image.Plane[] {new Image.Plane(raw1, 8, 4)});
        r.enqueue(img1);
        check(NativeViews.latch(), "first CPU plane frame uploaded");
        check(GLES30.uploadCalls == 1 && GLES30.lastUploadBuffer != null, "glTexSubImage2D received staging buffer");
        check(GLES30.lastUploadBuffer != raw1, "glTexSubImage2D must not receive raw locked Image.Plane buffer");
        java.nio.Buffer staged1 = GLES30.lastUploadBuffer;
        // Mutating raw1 after latch must not affect staged bytes.
        raw1.put(0, (byte) 0x7f);
        check((((ByteBuffer) staged1).get(0) & 0xff) == 1, "staging copy is detached from source plane");

        ByteBuffer raw2 = ByteBuffer.allocateDirect(16);
        for (int i = 0; i < 16; i++) raw2.put(i, (byte) (0x40 + i));
        Image img2 = new Image(2, 2, new Rect(0, 0, 2, 2), 20L, null, new Image.Plane[] {new Image.Plane(raw2, 8, 4)});
        r.enqueue(img2);
        check(NativeViews.latch(), "second CPU plane frame uploaded");
        check(GLES30.lastUploadBuffer == staged1, "staging buffer reused across same-size CPU uploads");
        check(GLES30.lastUploadBuffer != raw2, "second upload also detached from raw Image.Plane buffer");

        v.closed = true;
        NativeViews.views.remove(40);
        v.picture.drop();
        v.picture.letGo();
        NativeViews.latch();
        MBView.drainRetire();
        checkNoLeaks("cpuStagingReuse");
    }

    private static void testTransientZeroAndConcurrentCpuFallbackFlip() {
        resetAll();
        NativeViews.NView v = openPage(41);
        v.picture.ensureReader(64, 64);
        ImageReader r = ImageReader.created.get(0);

        // Single/double transient importHardwareBuffer==0 with unreadable planes must not lock cpuFallback.
        nativeSetForcedImport(0L);
        r.enqueue(new Image(64, 64, new Rect(0, 0, 64, 64), 1L, new HardwareBuffer(), null));
        NativeViews.latch();
        check(!v.picture.cpuFallback, "first transient 0 with unreadable plane keeps GPU mode");
        r.enqueue(new Image(64, 64, new Rect(0, 0, 64, 64), 2L, new HardwareBuffer(), null));
        NativeViews.latch();
        check(!v.picture.cpuFallback, "second transient 0 keeps GPU mode");

        // A valid GPU frame resets the transient failure counter.
        nativeSetForcedImport(-2L);
        r.enqueue(gpuImage(64, 64, 3L));
        check(NativeViews.latch(), "valid GPU frame succeeds after transient 0 failures");
        check(!v.picture.cpuFallback, "recovered GPU frame keeps GPU mode");

        // Three consecutive transient 0 failures with unreadable planes switch to cpuFallback.
        nativeSetForcedImport(0L);
        for (int i = 0; i < NativeViews.Picture.GPU_IMPORT_FAIL_LIMIT; i++) {
            r.enqueue(new Image(64, 64, new Rect(0, 0, 64, 64), 10L + i, new HardwareBuffer(), null));
            NativeViews.latch();
        }
        check(v.picture.cpuFallback, "consecutive transient 0 failures trigger cpuFallback");

        v.closed = true;
        NativeViews.views.remove(41);
        v.picture.drop();
        v.picture.letGo();
        NativeViews.latch();
        MBView.drainRetire();
        checkNoLeaks("transientZeroFallback");

        // Concurrent cpuFallback flip between tryHb snapshot and resolveImportAction must not leak EGLImage.
        resetAll();
        NativeViews.NView v2 = openPage(42);
        v2.picture.ensureReader(64, 64);
        ImageReader r2 = ImageReader.created.get(0);
        // Flip cpuFallback = true on the main-thread-visible picture flag right when getHardwareBuffer runs.
        final HardwareBuffer flippingHb = new HardwareBuffer() {
            // Note: latchImageReader calls img.getHardwareBuffer() before importHardwareBuffer();
            // flipping cpuFallback on the subsequent glActiveTexture/draw path or via a background thread
            // is simulated by setting cpuFallback while the import executes.
        };
        Thread flipper = new Thread(() -> {
            while (!Thread.currentThread().isInterrupted()) {
                v2.picture.cpuFallback = true;
            }
        });
        flipper.setDaemon(true);
        flipper.start();
        try {
            for (int i = 0; i < 200; i++) {
                v2.picture.cpuFallback = false;
                r2.enqueue(new Image(64, 64, new Rect(0, 0, 64, 64), 100L + i, flippingHb,
                        new Image.Plane[] {new Image.Plane(ByteBuffer.allocateDirect(64 * 64 * 4), 64 * 4, 4)}));
                NativeViews.latch();
                check(nativeLiveEgl() == 0,
                        "concurrent cpuFallback flip must not leak EGLImage on iteration " + i);
            }
        } finally {
            flipper.interrupt();
            try { flipper.join(1000); } catch (InterruptedException ignored) {}
        }
        v2.closed = true;
        NativeViews.views.remove(42);
        v2.picture.drop();
        v2.picture.letGo();
        NativeViews.latch();
        MBView.drainRetire();
        checkNoLeaks("concurrentCpuFallbackFlip");
    }

    private static void testOpenRoutingAndBrowserRefuse() {
        // API 28: Page (2), Site (3), Browser (5), and Video (1) all stay on SurfaceTexture.
        resetAll();
        Build.VERSION.SDK_INT = 28;
        int idP28 = NativeViews.open(2, "<p>hi</p>");
        int idS28 = NativeViews.open(3, "/site");
        int idB28 = NativeViews.open(5, "https://example.com");
        int idV28 = NativeViews.open(1, "https://example.com/v.mp4");
        check(idP28 > 0 && idS28 > 0 && idB28 > 0 && idV28 > 0, "open() succeeds on API 28");
        check(!NativeViews.views.get(idP28).picture.imageReader, "API 28 Page uses SurfaceTexture");
        check(!NativeViews.views.get(idS28).picture.imageReader, "API 28 Site uses SurfaceTexture");
        check(!NativeViews.views.get(idB28).picture.imageReader, "API 28 Browser uses SurfaceTexture");
        check(!NativeViews.views.get(idV28).picture.imageReader, "API 28 Video uses SurfaceTexture");
        NativeViews.Browser b28 = (NativeViews.Browser) NativeViews.views.get(idB28);
        b28.refuse("blocked");
        check(b28.picture.suppressed, "API 28 Browser.refuse() suppresses Picture");
        check(b28.picture.surface != null && b28.picture.surface.isValid(),
                "API 28 Browser.refuse() keeps SurfaceTexture Surface ownership");
        // Drop queued open() main-thread runnables (they construct real Android WebViews).
        Host.main.clear();
        for (int id : new int[] {idP28, idS28, idB28, idV28}) {
            NativeViews.NView nv = NativeViews.views.remove(id);
            nv.closed = true;
            nv.picture.drop();
            nv.picture.letGo();
        }
        NativeViews.latch();
        MBView.drainRetire();
        checkNoLeaks("openRefuseApi28");

        // API 36: Page (2), Site (3), Browser (5) use ImageReader; Video (1) stays on SurfaceTexture.
        resetAll();
        Build.VERSION.SDK_INT = 36;
        int idP36 = NativeViews.open(2, "<p>hi</p>");
        int idS36 = NativeViews.open(3, "/site");
        int idB36 = NativeViews.open(5, "https://example.com");
        int idV36 = NativeViews.open(1, "https://example.com/v.mp4");
        check(idP36 > 0 && idS36 > 0 && idB36 > 0 && idV36 > 0, "open() succeeds on API 36");
        check(NativeViews.views.get(idP36).picture.imageReader, "API 36 Page uses ImageReader");
        check(NativeViews.views.get(idS36).picture.imageReader, "API 36 Site uses ImageReader");
        check(NativeViews.views.get(idB36).picture.imageReader, "API 36 Browser uses ImageReader");
        check(!NativeViews.views.get(idV36).picture.imageReader, "API 36 Video stays on SurfaceTexture");
        NativeViews.Browser b36 = (NativeViews.Browser) NativeViews.views.get(idB36);
        b36.picture.ensureReader(64, 64);
        ImageReader rB = ImageReader.created.get(0);
        Surface sB = rB.getSurface();
        rB.enqueue(gpuImage(64, 64, 5L));
        check(NativeViews.latch(), "API 36 Browser shows frame before refuse()");
        check(nativeBoundTex(idB36) > 0, "API 36 Browser texture bound before refuse()");
        b36.refuse("blocked");
        check(b36.picture.suppressed && !sB.isValid(), "API 36 Browser.refuse() suppresses Picture and releases Surface");
        NativeViews.latch();
        check(nativeBoundTex(idB36) == 0 && rB.isClosed(), "API 36 Browser.refuse() clears bound texture and closes reader");
        Host.main.clear();
        for (int id : new int[] {idP36, idS36, idB36, idV36}) {
            NativeViews.NView nv = NativeViews.views.remove(id);
            nv.closed = true;
            nv.picture.drop();
            nv.picture.letGo();
        }
        NativeViews.latch();
        MBView.drainRetire();
        checkNoLeaks("openRefuseApi36");
    }

    public static void main(String[] args) {
        testFenceTimeoutRetainsAndUsesPictureFrame();
        testFenceZeroAndWaitErrorCallFinish();
        testCloseBeforeContextLostSkipsStaleGlOps();
        testSuppressUsesPictureFrameAndClearsOnIdle();
        testDropDoesNotBlankBeforeRetire();
        testContinuousResizePreservesFrames();
        testIncompleteFboPreservesOnscreenTex();
        testSameSizeMidBlitResizeKeepsPartSynced();
        testImageReaderRuntimeExceptionFallback();
        testStaleRetiredReaderNeverOverwritesNewerShownFrame();
        testSameSlotUnlatchedFrameKeptOnResize();
        testOneModeDropTerminatesAndQueuesBeforeWake();
        testApi26And28StayOnSurfaceTextureGpuPath();
        testSuppressedRefuseLatchLostClose();
        testSuppressedRefuseClose();
        testReaderSurfaceReleasedOnMainBeforeLatch();
        testCpuUploadStagesIntoReusableBuffer();
        testTransientZeroAndConcurrentCpuFallbackFlip();
        testOpenRoutingAndBrowserRefuse();
        System.out.println("NativeViewsStateTest: ok");
    }
}
