package dev.invar;

import android.content.Context;
import android.graphics.Rect;
import android.graphics.SurfaceTexture;
import android.hardware.HardwareBuffer;
import android.media.Image;
import android.media.ImageReader;
import android.opengl.GLES30;
import android.os.Build;
import android.view.Choreographer;
import android.view.MotionEvent;
import android.view.Surface;
import android.view.View;
import android.widget.FrameLayout;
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
        NativeViews.layer = null;
        NativeViews.focusedOnce = false;
        NativeViews.afterFocus.clear();
        NativeViews.zOrder.clear();
        NativeViews.cookiesClearing = false;
        NativeViews.afterCookies.clear();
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

    private static final class RecordingView extends NativeViews.NView {
        int movedCount;
        String modeAtPut;
        float slopAtPut;
        float[] coversAtPut;
        int webDownCount;
        int webMoveCount;
        Runnable onPartOf;

        RecordingView(int id, int kind) {
            super(id, kind);
        }

        @Override
        void partOf(float[] to, float[] was, boolean shown) {
            if (onPartOf != null) onPartOf.run();
            super.partOf(to, was, shown);
        }

        @Override
        void make(Context c) {
            View webStub = new View(c) {
                @Override
                public boolean onTouchEvent(MotionEvent e) {
                    if (e.getActionMasked() == MotionEvent.ACTION_DOWN) webDownCount++;
                    else if (e.getActionMasked() == MotionEvent.ACTION_MOVE) webMoveCount++;
                    return true;
                }
            };
            clip.addView(webStub, new FrameLayout.LayoutParams(0, 0));
        }

        @Override
        void moved() {
            movedCount++;
            modeAtPut = clip.mode;
            slopAtPut = clip.slop;
            coversAtPut = clip.covers == null ? null : clip.covers.clone();
        }
    }

    private static void invokeMake(NativeViews.NView v, int kind) {
        try {
            java.lang.reflect.Method m = NativeViews.class.getDeclaredMethod("make", NativeViews.NView.class, int.class);
            m.setAccessible(true);
            m.invoke(null, v, kind);
        } catch (ReflectiveOperationException e) {
            throw new RuntimeException(e);
        }
    }

    private static RecordingView openDeferredView(int id, int kind) {
        RecordingView v = new RecordingView(id, kind);
        v.picture = new NativeViews.Picture(id, null, true);
        NativeViews.views.put(id, v);
        return v;
    }

    private static void testPendingModeAndSlopReplayedBeforePutWithAppDensityFallback() {
        resetAll();
        NativeViews.layer = new FrameLayout(new Context());
        NativeViews.focusedOnce = false;
        RecordingView v = openDeferredView(51, 5);
        NativeViews.afterFocus.add(() -> invokeMake(v, 5));

        // Early startup before Host.view is attached must fall back to MBView.appDensity.
        Host.view = null;
        MBView.appDensity = 3.0f;
        NativeViews.tell(51, 2, "vertical 12.5");
        NativeViews.place(51, 0, 0, 100, 200, 0, 0, 100, 200, 0, 0, 0, 0, true);
        Host.main.drain();
        check(v.clip == null, "view stays unmade before focused()");

        // Also verify density == 0f falls back to MBView.appDensity on a second deferred view.
        RecordingView vZero = openDeferredView(52, 5);
        NativeViews.afterFocus.add(() -> invokeMake(vZero, 5));
        Host.view = new MBView();
        Host.view.density = 0f;
        MBView.appDensity = 2.5f;
        NativeViews.tell(52, 2, "through 8");
        NativeViews.place(52, 0, 0, 100, 200, 0, 0, 100, 200, 0, 0, 0, 0, true);
        Host.main.drain();

        NativeViews.focused();
        Host.main.drain();

        check(v.clip != null, "afterFocus created clip for view 51");
        check(v.movedCount == 1, "put() ran during make() for view 51");
        check("vertical".equals(v.modeAtPut), "pending mode must be replayed before put() (got " + v.modeAtPut + ")");
        check(Math.abs(v.slopAtPut - 37.5f) < 1e-4f,
                "pending slop must use MBView.appDensity fallback before put() (got " + v.slopAtPut + ")");
        check("vertical".equals(v.clip.mode) && Math.abs(v.clip.slop - 37.5f) < 1e-4f,
                "clip retains replayed mode/slop");
        check("vertical".equals(v.touchMode) && Math.abs(v.touchSlopPt - 12.5f) < 1e-4f,
                "logical touchMode/touchSlopPt retained for future rescale()");

        check(vZero.clip != null && vZero.movedCount == 1, "afterFocus created and placed view 52");
        check("through".equals(vZero.modeAtPut) && Math.abs(vZero.slopAtPut - 20.0f) < 1e-4f,
                "density==0f fell back to MBView.appDensity (mode=" + vZero.modeAtPut + " slop=" + vZero.slopAtPut + ")");

        NativeViews.close(51);
        NativeViews.close(52);
        Host.main.drain();
        NativeViews.latch();
        MBView.drainRetire();
        checkNoLeaks("pendingModeSlop");
    }

    private static void testPendingCoversAndClearAcrossAfterFocusAndAfterCookies() {
        resetAll();
        NativeViews.layer = new FrameLayout(new Context());
        Host.view.density = 2.0f;
        MBView.appDensity = 2.0f;

        // Path A (afterFocus): non-empty covers delivered before make() apply before put().
        NativeViews.focusedOnce = false;
        RecordingView v1 = openDeferredView(61, 5);
        NativeViews.afterFocus.add(() -> invokeMake(v1, 5));
        NativeViews.tell(61, 4, "10 20 110 120");
        NativeViews.place(61, 0, 0, 200, 400, 0, 0, 200, 400, 0, 0, 0, 0, true);
        Host.main.drain();
        check(v1.clip == null, "view 61 deferred in afterFocus");

        NativeViews.focused();
        Host.main.drain();
        check(v1.clip != null && v1.movedCount == 1, "view 61 made and placed");
        check(v1.coversAtPut != null && v1.coversAtPut.length == 4
                        && Math.abs(v1.coversAtPut[0] - 20f) < 1e-4f
                        && Math.abs(v1.coversAtPut[1] - 40f) < 1e-4f
                        && Math.abs(v1.coversAtPut[2] - 220f) < 1e-4f
                        && Math.abs(v1.coversAtPut[3] - 240f) < 1e-4f,
                "pending covers must be replayed before put()");
        check(v1.clip.covers.length == 4 && Math.abs(v1.clip.covers[3] - 240f) < 1e-4f,
                "clip.covers reflects replayed covers");
        check(v1.coversPt != null && v1.coversPt.length == 4 && Math.abs(v1.coversPt[3] - 120f) < 1e-4f,
                "logical coversPt retained for future rescale()");

        // Path B (afterCookies): non-empty covers followed by empty "" clear before make() leaves empty covers.
        NativeViews.cookiesClearing = true;
        RecordingView v2 = openDeferredView(62, 5);
        NativeViews.afterCookies.add(() -> invokeMake(v2, 5));
        NativeViews.tell(62, 4, "5 10 50 60");
        Host.main.drain();
        NativeViews.tell(62, 4, "");
        NativeViews.place(62, 0, 0, 200, 400, 0, 0, 200, 400, 0, 0, 0, 0, true);
        Host.main.drain();
        check(v2.clip == null, "view 62 deferred in afterCookies");

        // Flush afterCookies as clearCookies() completion does.
        NativeViews.cookiesClearing = false;
        for (Runnable r : new java.util.ArrayList<>(NativeViews.afterCookies)) r.run();
        NativeViews.afterCookies.clear();
        Host.main.drain();
        check(v2.clip != null && v2.movedCount == 1, "view 62 made and placed after cookies cleared");
        check(v2.coversAtPut != null && v2.coversAtPut.length == 0,
                "empty covers clear before make() must overwrite prior pending covers (got len="
                        + (v2.coversAtPut == null ? -1 : v2.coversAtPut.length) + ")");
        check(v2.clip.covers.length == 0, "clip.covers is empty after pre-make clear");
        check(v2.coversPt != null && v2.coversPt.length == 0, "logical coversPt is empty after pre-make clear");

        NativeViews.close(61);
        NativeViews.close(62);
        Host.main.drain();
        NativeViews.latch();
        MBView.drainRetire();
        checkNoLeaks("pendingCoversAndClear");
    }

    private static void testPendingRaiseReplayedAfterLayerAddView() {
        resetAll();
        FrameLayout layer = new FrameLayout(new Context());
        NativeViews.layer = layer;
        NativeViews.focusedOnce = false;

        RecordingView v = openDeferredView(71, 5);
        NativeViews.afterFocus.add(() -> invokeMake(v, 5));
        NativeViews.tell(71, 5, "");
        Host.main.drain();
        check(v.clip == null, "view 71 deferred before focused()");

        // Add another sibling child so bringToFront() can also be observed on layer order.
        android.view.View sibling = new android.view.View(layer.getContext());
        layer.addView(sibling, new FrameLayout.LayoutParams(0, 0));

        NativeViews.focused();
        Host.main.drain();
        check(v.clip != null, "view 71 made after focused()");
        check(v.clip.getParent() == layer, "clip attached to layer");
        check(layer.children.get(layer.children.size() - 1) == v.clip, "raised clip is top child in layer");
        check(NativeViews.zOrder.contains(v), "view 71 tracked in zOrder");

        NativeViews.close(71);
        Host.main.drain();
        NativeViews.latch();
        MBView.drainRetire();
        checkNoLeaks("pendingRaise");
    }

    private static void testCloseBeforeMakeClearsPendingAndBlocksLateTell() {
        resetAll();
        NativeViews.layer = new FrameLayout(new Context());
        NativeViews.focusedOnce = false;

        RecordingView v = openDeferredView(81, 5);
        NativeViews.afterFocus.add(() -> invokeMake(v, 5));

        // Queue mode/slop, covers, raise, and place before make(), then drain so pending* are populated.
        NativeViews.tell(81, 2, "vertical 6");
        NativeViews.tell(81, 4, "1 2 30 40");
        NativeViews.tell(81, 5, "");
        NativeViews.place(81, 0, 0, 100, 100, 0, 0, 100, 100, 0, 0, 0, 0, true);
        Host.main.drain();
        check(v.clip == null, "view 81 still unmade before close()");

        // Queue another batch of tells that are still in flight on Host.main when close() runs.
        NativeViews.tell(81, 2, "through 9");
        NativeViews.tell(81, 4, "9 9 99 99");
        NativeViews.tell(81, 5, "");
        NativeViews.close(81);
        Host.main.drain();

        // Trigger focused() after close(): make() must not create clip or replay pending state.
        NativeViews.focused();
        Host.main.drain();

        check(v.closed, "view 81 marked closed");
        check(v.clip == null, "closed view must not be made or replayed on focused()");
        check(v.movedCount == 0, "closed view must not run put()");
        check(v.pendingTo == null && !v.pendingShown, "close() cleared pendingTo/pendingShown");
        check(v.touchMode == null && v.touchSlopPt == 0f, "close() cleared touchMode/touchSlopPt");
        check(v.coversPt == null, "close() cleared coversPt");
        check(v.touchDensity == 0f && !v.touchDensityExplicit, "close() cleared touchDensity/touchDensityExplicit");
        check(!NativeViews.zOrder.contains(v), "close() removed view from zOrder");

        // Simulate a late tell() that observed v right before views.remove(id) (v.closed is already true).
        NativeViews.views.put(81, v);
        NativeViews.tell(81, 2, "vertical 4");
        NativeViews.tell(81, 4, "2 4 6 8");
        NativeViews.tell(81, 5, "");
        NativeViews.views.remove(81);
        Host.main.drain();
        check(v.touchMode == null && v.touchSlopPt == 0f,
                "late tell(what==2) after close() must not write touchMode/touchSlopPt");
        check(v.coversPt == null,
                "late tell(what==4) after close() must not write coversPt");
        check(!NativeViews.zOrder.contains(v),
                "late tell(what==5) after close() must not re-add to zOrder");

        NativeViews.latch();
        MBView.drainRetire();
        checkNoLeaks("closeBeforeMakePending");
    }

    private static void enqueueOpenInZOrder(RecordingView v, java.util.List<Runnable> queue, int kind) {
        Host.main.post(() -> {
            if (v.closed) return;
            if (!NativeViews.zOrder.contains(v)) NativeViews.zOrder.add(v);
            queue.add(() -> invokeMake(v, kind));
        });
    }

    private static boolean sendDown(View target, float x, float y) {
        MotionEvent down = MotionEvent.obtain(10L, 10L, MotionEvent.ACTION_DOWN, x, y, 0);
        boolean handled = target.dispatchTouchEvent(down);
        down.recycle();
        return handled;
    }

    private static boolean sendMove(View target, float x, float y, long t) {
        MotionEvent move = MotionEvent.obtain(10L, t, MotionEvent.ACTION_MOVE, x, y, 0);
        boolean handled = target.dispatchTouchEvent(move);
        move.recycle();
        return handled;
    }

    private static void testMultiSiblingZOrderAndTouchOwnership() {
        // Scenario 1: unfocused open(A) -> open(B) -> tell(B,5) -> tell(A,5) -> place(100x100) -> focused()
        // Final order must be B below, A above, and tap at (10,10) hits A.
        resetAll();
        FrameLayout layer = new FrameLayout(new Context());
        NativeViews.layer = layer;
        NativeViews.focusedOnce = false;
        Host.view.density = 1f;
        MBView.appDensity = 1f;

        RecordingView a = openDeferredView(91, 5);
        enqueueOpenInZOrder(a, NativeViews.afterFocus, 5);
        RecordingView b = openDeferredView(92, 5);
        enqueueOpenInZOrder(b, NativeViews.afterFocus, 5);
        NativeViews.tell(92, 5, "");
        NativeViews.tell(91, 5, "");
        NativeViews.place(91, 0, 0, 100, 100, 0, 0, 100, 100, 0, 0, 0, 0, true);
        NativeViews.place(92, 0, 0, 100, 100, 0, 0, 100, 100, 0, 0, 0, 0, true);
        Host.main.drain();
        NativeViews.focused();
        Host.main.drain();

        check(layer.children.indexOf(b.clip) < layer.children.indexOf(a.clip),
                "afterFocus: B must stay below A when A was raised after B (order=" + layer.children + ")");
        check(sendDown(layer, 10f, 10f), "tap (10,10) handled by top sibling");
        check(a.webDownCount == 1 && b.webDownCount == 0,
                "tap (10,10) must hit A (a=" + a.webDownCount + " b=" + b.webDownCount + ")");

        // Scenario 2: afterCookies reverse order (A raised over B), plus mounting one early and one deferred.
        resetAll();
        FrameLayout layer2 = new FrameLayout(new Context());
        NativeViews.layer = layer2;
        NativeViews.focusedOnce = true;
        NativeViews.cookiesClearing = true;
        Host.view.density = 1f;
        MBView.appDensity = 1f;

        RecordingView c1 = openDeferredView(93, 5);
        enqueueOpenInZOrder(c1, NativeViews.afterCookies, 5);
        RecordingView c2 = openDeferredView(94, 5);
        enqueueOpenInZOrder(c2, NativeViews.afterCookies, 5);
        NativeViews.tell(94, 5, "");
        NativeViews.tell(93, 5, "");
        NativeViews.place(93, 0, 0, 100, 100, 0, 0, 100, 100, 0, 0, 0, 0, true);
        NativeViews.place(94, 0, 0, 100, 100, 0, 0, 100, 100, 0, 0, 0, 0, true);
        Host.main.drain();
        NativeViews.cookiesClearing = false;
        for (Runnable r : new java.util.ArrayList<>(NativeViews.afterCookies)) r.run();
        NativeViews.afterCookies.clear();
        Host.main.drain();
        check(layer2.children.indexOf(c2.clip) < layer2.children.indexOf(c1.clip),
                "afterCookies: c2 must stay below c1");
        check(sendDown(layer2, 10f, 10f) && c1.webDownCount == 1 && c2.webDownCount == 0,
                "afterCookies: tap hits c1");

        // Scenario 3: 3 views (A, B, C) with out-of-order raises and staggered make(), then moveTo(newLayer).
        // Desired zOrder: B (bottom) < C (middle) < A (top).
        // Mount order: A first (already mounted), then C, then B (deferred) -> B must NOT jump above C or A!
        resetAll();
        FrameLayout layer3 = new FrameLayout(new Context());
        NativeViews.layer = layer3;
        NativeViews.focusedOnce = false;
        Host.view.density = 1f;
        MBView.appDensity = 1f;

        java.util.List<Runnable> qA = new java.util.ArrayList<>();
        java.util.List<Runnable> qB = new java.util.ArrayList<>();
        java.util.List<Runnable> qC = new java.util.ArrayList<>();
        RecordingView vA = openDeferredView(95, 5);
        enqueueOpenInZOrder(vA, qA, 5);
        RecordingView vB = openDeferredView(96, 5);
        enqueueOpenInZOrder(vB, qB, 5);
        RecordingView vC = openDeferredView(97, 5);
        enqueueOpenInZOrder(vC, qC, 5);
        // Raise order: B, then C, then A -> zOrder = [B, C, A].
        NativeViews.tell(96, 5, "");
        NativeViews.tell(97, 5, "");
        NativeViews.tell(95, 5, "");
        NativeViews.place(95, 0, 0, 100, 100, 0, 0, 100, 100, 0, 0, 0, 0, true);
        NativeViews.place(96, 0, 0, 100, 100, 0, 0, 100, 100, 0, 0, 0, 0, true);
        NativeViews.place(97, 0, 0, 100, 100, 0, 0, 100, 100, 0, 0, 0, 0, true);
        Host.main.drain();

        // Mount A first (mounted early), then C, then B last.
        for (Runnable r : qA) r.run();
        for (Runnable r : qC) r.run();
        for (Runnable r : qB) r.run();
        Host.main.drain();

        int iB = layer3.children.indexOf(vB.clip);
        int iC = layer3.children.indexOf(vC.clip);
        int iA = layer3.children.indexOf(vA.clip);
        check(iB >= 0 && iB < iC && iC < iA,
                "3-view staggered make must preserve zOrder B < C < A (got B=" + iB + " C=" + iC + " A=" + iA + ")");
        check(sendDown(layer3, 10f, 10f) && vA.webDownCount == 1 && vB.webDownCount == 0 && vC.webDownCount == 0,
                "3-view staggered make: tap hits A");

        // moveTo(newLayer) must preserve zOrder B < C < A and touch ownership (even with partial pre-move).
        FrameLayout layer4 = new FrameLayout(new Context());
        NativeViews.moveTo(layer4);
        int mB = layer4.children.indexOf(vB.clip);
        int mC = layer4.children.indexOf(vC.clip);
        int mA = layer4.children.indexOf(vA.clip);
        check(mB >= 0 && mB < mC && mC < mA,
                "moveTo(newLayer) must preserve zOrder B < C < A (got B=" + mB + " C=" + mC + " A=" + mA + ")");
        check(sendDown(layer4, 10f, 10f) && vA.webDownCount == 2 && vB.webDownCount == 0 && vC.webDownCount == 0,
                "moveTo(newLayer): tap hits A");

        for (int id : new int[] {95, 96, 97}) NativeViews.close(id);
        Host.main.drain();
        NativeViews.latch();
        MBView.drainRetire();
        checkNoLeaks("multiSiblingZOrder");
    }

    private static void testDensityRescaleAndSplitFallbackWithTouchFrame() {
        // 1. d=2 deferred tell(2,"vertical 8") + tell(4,"10 10 20 20") + place(100x100) -> rescale(3) -> focused()
        resetAll();
        FrameLayout layer = new FrameLayout(new Context());
        NativeViews.layer = layer;
        NativeViews.focusedOnce = false;
        Host.view.density = 2f;
        MBView.appDensity = 2f;

        RecordingView v = openDeferredView(101, 5);
        enqueueOpenInZOrder(v, NativeViews.afterFocus, 5);
        NativeViews.tell(101, 2, "vertical 8");
        NativeViews.tell(101, 4, "10 10 20 20");
        NativeViews.place(101, 0, 0, 100, 100, 0, 0, 100, 100, 0, 0, 0, 0, true);
        Host.main.drain();

        Host.view.density = 3f;
        MBView.appDensity = 3f;
        NativeViews.rescale(3f);
        NativeViews.focused();
        Host.main.drain();

        check(v.clip != null, "deferred rescaled view made");
        check(Math.abs(v.at[2] - 300f) < 0.5f && Math.abs(v.at[3] - 300f) < 0.5f,
                "geometry rescaled to 300x300px (got " + v.at[2] + "x" + v.at[3] + ")");
        check(Math.abs(v.clip.slop - 24f) < 1e-4f, "slop rescaled to 24px (got " + v.clip.slop + ")");
        check(v.clip.covers.length == 4
                        && Math.abs(v.clip.covers[0] - 30f) < 1e-4f
                        && Math.abs(v.clip.covers[1] - 30f) < 1e-4f
                        && Math.abs(v.clip.covers[2] - 60f) < 1e-4f
                        && Math.abs(v.clip.covers[3] - 60f) < 1e-4f,
                "covers rescaled to [30,30,60,60]");

        // Real TouchFrame hit-testing at d=3:
        // (25,25) is outside covers [30,30,60,60] -> goes to WebView.
        check(sendDown(layer, 25f, 25f) && v.webDownCount == 1, "(25,25) passes to WebView");
        // Vertical move 20px (<= 24px slop) -> stays with WebView, not taken by canvas.
        Host.view.canvasTouchActions.clear();
        check(sendMove(layer, 25f, 45f, 20L) && v.webMoveCount == 1 && !v.clip.taken,
                "20px vertical move stays under 24px slop");
        // Vertical move 25px (> 24px slop) -> taken by canvas.
        check(sendMove(layer, 25f, 50f, 30L) && v.clip.taken && !Host.view.canvasTouchActions.isEmpty(),
                "25px vertical move exceeds 24px slop and is taken by canvas");
        // (50,50) is inside covers [30,30,60,60] -> rejected by TouchFrame so canvas overlay handles it.
        check(!sendDown(layer, 50f, 50f) && v.webDownCount == 1,
                "(50,50) inside rescaled covers passes through TouchFrame to overlay");

        // 2. Mounted view rescale(3 -> 2 -> 3) and unplaced deferred view rescale(2 -> 3).
        Host.view.density = 2f;
        MBView.appDensity = 2f;
        NativeViews.rescale(2f);
        Host.main.drain();
        check(Math.abs(v.clip.slop - 16f) < 1e-4f && Math.abs(v.clip.covers[2] - 40f) < 1e-4f,
                "mounted view rescale 3->2 updated slop=16 covers[2]=40");
        Host.view.density = 3f;
        MBView.appDensity = 3f;
        NativeViews.rescale(3f);
        Host.main.drain();
        check(Math.abs(v.clip.slop - 24f) < 1e-4f && Math.abs(v.clip.covers[2] - 60f) < 1e-4f,
                "mounted view rescale 2->3 updated slop=24 covers[2]=60");

        // Unplaced deferred view (toldTo == null) receives rescale(2 -> 3) before make().
        NativeViews.focusedOnce = false;
        Host.view.density = 2f;
        MBView.appDensity = 2f;
        RecordingView vUnplaced = openDeferredView(102, 5);
        enqueueOpenInZOrder(vUnplaced, NativeViews.afterFocus, 5);
        NativeViews.tell(102, 2, "vertical 8");
        NativeViews.tell(102, 4, "10 10 20 20");
        Host.main.drain();
        Host.view.density = 3f;
        MBView.appDensity = 3f;
        NativeViews.rescale(3f);
        NativeViews.focused();
        Host.main.drain();
        check(vUnplaced.clip != null && Math.abs(vUnplaced.clip.slop - 24f) < 1e-4f
                        && Math.abs(vUnplaced.clip.covers[2] - 60f) < 1e-4f,
                "unplaced deferred view rescale(2->3) updated slop=24 covers[2]=60");

        // 3. Split density: Host.view.density=3 while MBView.appDensity=2 -> both place and tell use 2f.
        NativeViews.focusedOnce = false;
        Host.view.density = 3f;
        MBView.appDensity = 2f;
        RecordingView vSplit = openDeferredView(103, 5);
        enqueueOpenInZOrder(vSplit, NativeViews.afterFocus, 5);
        NativeViews.place(103, 0, 0, 100, 100, 0, 0, 100, 100, 0, 0, 0, 0, true);
        NativeViews.tell(103, 2, "vertical 8");
        NativeViews.tell(103, 4, "10 10 20 20");
        Host.main.drain();
        NativeViews.focused();
        Host.main.drain();
        check(Math.abs(vSplit.at[2] - 200f) < 0.5f && Math.abs(vSplit.clip.slop - 16f) < 1e-4f
                        && Math.abs(vSplit.clip.covers[2] - 40f) < 1e-4f,
                "split Host.view.density=3 vs appDensity=2 consistently uses 2f");

        // 4. Null Host.view & invalid appDensity temporarily falls back to 1f, then recovers to 3f before focused().
        NativeViews.focusedOnce = false;
        Host.view = null;
        MBView.appDensity = 0f;
        RecordingView vRecover = openDeferredView(104, 5);
        enqueueOpenInZOrder(vRecover, NativeViews.afterFocus, 5);
        NativeViews.tell(104, 2, "vertical 8");
        NativeViews.tell(104, 4, "10 10 20 20");
        Host.main.drain();
        Host.view = new MBView();
        Host.view.density = 3f;
        MBView.appDensity = 3f;
        NativeViews.focused();
        Host.main.drain();
        check(Math.abs(vRecover.clip.slop - 24f) < 1e-4f && Math.abs(vRecover.clip.covers[2] - 60f) < 1e-4f,
                "fallback 1f recovers to 3f when appDensity=3f before focused() (slop=" + vRecover.clip.slop + ")");

        for (int id : new int[] {101, 102, 103, 104}) NativeViews.close(id);
        Host.main.drain();
        NativeViews.latch();
        MBView.drainRetire();
        checkNoLeaks("densityRescaleAndSplit");
    }

    private static void testMalformedTellModeAndCoversInputs() {
        resetAll();
        FrameLayout layer = new FrameLayout(new Context());
        NativeViews.layer = layer;
        NativeViews.focusedOnce = false;
        Host.view.density = 1f;
        MBView.appDensity = 1f;

        // Cold-start (before make) malformed inputs must not throw and must sanitize/clear.
        RecordingView v = openDeferredView(111, 5);
        enqueueOpenInZOrder(v, NativeViews.afterFocus, 5);
        NativeViews.place(111, 0, 0, 200, 200, 0, 0, 200, 200, 0, 0, 0, 0, true);
        NativeViews.tell(111, 2, " ");
        NativeViews.tell(111, 2, "");
        NativeViews.tell(111, 2, "vertical NaN");
        NativeViews.tell(111, 2, "vertical -5");
        NativeViews.tell(111, 4, "0 0 Infinity Infinity");
        Host.main.drain();
        NativeViews.focused();
        Host.main.drain();

        check(v.clip != null, "view 111 made after malformed cold-start tells");
        check("vertical".equals(v.clip.mode) && v.clip.slop == 0f,
                "negative/NaN slop clamped to 0f on cold start (mode=" + v.clip.mode + " slop=" + v.clip.slop + ")");
        check(v.clip.covers.length == 0, "Infinity covers cleared to empty on cold start");
        check(sendDown(layer, 190f, 190f) && v.webDownCount == 1,
                "point (190,190) passes to WebView after Infinity covers cleared");

        // Warm-start (after make) malformed inputs must also not throw and must clear NaN/Infinity covers.
        NativeViews.tell(111, 4, "10 10 200 200");
        Host.main.drain();
        check(v.clip.covers.length == 4, "valid warm covers installed");
        NativeViews.tell(111, 2, " ");
        NativeViews.tell(111, 2, "");
        NativeViews.tell(111, 2, "vertical NaN");
        NativeViews.tell(111, 2, "vertical -5");
        NativeViews.tell(111, 4, "0 0 NaN 10");
        Host.main.drain();
        check("vertical".equals(v.clip.mode) && v.clip.slop == 0f,
                "warm malformed mode/slop sanitized (mode=" + v.clip.mode + " slop=" + v.clip.slop + ")");
        check(v.clip.covers.length == 0, "warm NaN covers cleared to empty");
        check(sendDown(layer, 190f, 190f) && v.webDownCount == 2,
                "point (190,190) passes to WebView after warm NaN covers cleared");

        NativeViews.close(111);
        Host.main.drain();
        NativeViews.latch();
        MBView.drainRetire();
        checkNoLeaks("malformedTellInputs");
    }

    private static void testRescaleAtomicityWindow() {
        resetAll();
        FrameLayout layer = new FrameLayout(new Context());
        NativeViews.layer = layer;
        NativeViews.focusedOnce = true;
        Host.view.density = 2f;
        MBView.appDensity = 2f;

        RecordingView v = openDeferredView(121, 5);
        Host.main.post(() -> {
            if (!NativeViews.zOrder.contains(v)) NativeViews.zOrder.add(v);
            invokeMake(v, 5);
        });
        NativeViews.place(121, 0, 0, 100, 100, 0, 0, 100, 100, 0, 0, 0, 0, true);
        NativeViews.tell(121, 2, "vertical 8");
        NativeViews.tell(121, 4, "10 10 20 20");
        Host.main.drain();
        check(Math.abs(v.at[2] - 200f) < 0.5f && Math.abs(v.clip.slop - 16f) < 1e-4f
                        && Math.abs(v.clip.covers[0] - 20f) < 1e-4f && Math.abs(v.clip.covers[2] - 40f) < 1e-4f,
                "warm d=2 baseline: 200px, slop=16, covers=[20,40]^2");

        // Switch to d=3: inside partOf(), main queue must still be empty (0 enqueued tasks) so old 200px frame
        // keeps old slop=16 and covers=[20,40]^2 without any pre-put density drift.
        final int[] queuedAtPartOf = {-1};
        v.onPartOf = () -> {
            queuedAtPartOf[0] = Host.main.pendingCount();
            check(queuedAtPartOf[0] == 0,
                    "rescale(2->3) must not enqueue main-thread applyTouch before place() publishes lastTo (queued="
                            + queuedAtPartOf[0] + ")");
            check(Math.abs(v.at[2] - 200f) < 0.5f && Math.abs(v.clip.slop - 16f) < 1e-4f
                            && Math.abs(v.clip.covers[0] - 20f) < 1e-4f && Math.abs(v.clip.covers[2] - 40f) < 1e-4f,
                    "during partOf window, geometry and touch config stay aligned at d=2");
            // (25,25) is inside d=2 covers [20,40]^2 -> rejected by TouchFrame; (50,50) is outside -> hits WebView.
            int downsBefore = v.webDownCount;
            check(!sendDown(layer, 25f, 25f) && v.webDownCount == downsBefore,
                    "during partOf window, (25,25) still covered at d=2");
            check(sendDown(layer, 50f, 50f) && v.webDownCount == downsBefore + 1,
                    "during partOf window, (50,50) still reaches WebView at d=2");
            // 20px vertical drag > 16px d=2 slop -> taken by canvas.
            Host.view.canvasTouchActions.clear();
            check(sendMove(layer, 50f, 70f, 20L) && v.clip.taken && !Host.view.canvasTouchActions.isEmpty(),
                    "during partOf window, 20px vertical drag still exceeds d=2 slop=16");
        };
        Host.view.density = 3f;
        MBView.appDensity = 3f;
        NativeViews.rescale(3f);
        v.onPartOf = null;
        check(queuedAtPartOf[0] == 0, "partOf hook ran during rescale(2->3)");
        int enqueuedUp = Host.main.pendingCount();
        check(enqueuedUp == 1,
                "rescale(2->3) must enqueue exactly 1 atomic main-thread runnable (got " + enqueuedUp + ")");
        Host.main.drain();
        check(Math.abs(v.at[2] - 300f) < 0.5f && Math.abs(v.clip.slop - 24f) < 1e-4f
                        && Math.abs(v.clip.covers[0] - 30f) < 1e-4f && Math.abs(v.clip.covers[2] - 60f) < 1e-4f,
                "after single runnable drains, view atomically converges to 300px, slop=24, covers=[30,60]^2");

        // Reverse rescale(3->2): verify exact same atomicity (0 queued at partOf, 1 runnable total).
        queuedAtPartOf[0] = -1;
        v.onPartOf = () -> {
            queuedAtPartOf[0] = Host.main.pendingCount();
            check(queuedAtPartOf[0] == 0,
                    "rescale(3->2) must not enqueue applyTouch before place() (queued=" + queuedAtPartOf[0] + ")");
            check(Math.abs(v.at[2] - 300f) < 0.5f && Math.abs(v.clip.slop - 24f) < 1e-4f
                            && Math.abs(v.clip.covers[2] - 60f) < 1e-4f,
                    "during reverse partOf window, geometry and touch config stay aligned at d=3");
        };
        Host.view.density = 2f;
        MBView.appDensity = 2f;
        NativeViews.rescale(2f);
        v.onPartOf = null;
        check(queuedAtPartOf[0] == 0, "partOf hook ran during rescale(3->2)");
        int enqueuedDown = Host.main.pendingCount();
        check(enqueuedDown == 1,
                "rescale(3->2) must enqueue exactly 1 atomic main-thread runnable (got " + enqueuedDown + ")");
        Host.main.drain();
        check(Math.abs(v.at[2] - 200f) < 0.5f && Math.abs(v.clip.slop - 16f) < 1e-4f
                        && Math.abs(v.clip.covers[2] - 40f) < 1e-4f,
                "after reverse runnable drains, view atomically converges to 200px, slop=16, covers=[20,40]^2");

        NativeViews.close(121);
        Host.main.drain();
        NativeViews.latch();
        MBView.drainRetire();
        checkNoLeaks("rescaleAtomicityWindow");
    }

    private static void testMoveToPreservesOverlaySiblingAndFixesInvertedSubset() {
        // Case 1: Same-layer moveTo(layer) on [N, O] must keep [N, O], O keeps receiving DOWN, 0 bringToFront.
        resetAll();
        FrameLayout layer = new FrameLayout(new Context());
        NativeViews.layer = layer;
        NativeViews.focusedOnce = true;
        Host.view.density = 1f;
        MBView.appDensity = 1f;

        RecordingView n = openDeferredView(131, 5);
        Host.main.post(() -> {
            if (!NativeViews.zOrder.contains(n)) NativeViews.zOrder.add(n);
            invokeMake(n, 5);
        });
        NativeViews.place(131, 0, 0, 100, 100, 0, 0, 100, 100, 0, 0, 0, 0, true);
        Host.main.drain();

        final int[] overlayDowns = {0};
        View overlay = new View(layer.getContext()) {
            @Override
            public boolean onTouchEvent(MotionEvent e) {
                if (e.getActionMasked() == MotionEvent.ACTION_DOWN) overlayDowns[0]++;
                return true;
            }
        };
        layer.addView(overlay, new FrameLayout.LayoutParams(100, 100));
        check(layer.indexOfChild(n.clip) == 0 && layer.indexOfChild(overlay) == 1, "initial same-layer [N, O]");

        int btfBefore = n.clip.bringToFrontCalls;
        NativeViews.moveTo(layer);
        check(layer.indexOfChild(n.clip) == 0 && layer.indexOfChild(overlay) == 1,
                "same-layer moveTo(layer) must keep [N, O] (N=" + layer.indexOfChild(n.clip)
                        + " O=" + layer.indexOfChild(overlay) + ")");
        check(n.clip.bringToFrontCalls == btfBefore,
                "same-layer moveTo(layer) must not call bringToFront (calls=" + n.clip.bringToFrontCalls + ")");
        check(sendDown(layer, 10f, 10f) && overlayDowns[0] == 1 && n.webDownCount == 0,
                "overlay O still receives DOWN above N after same-layer moveTo");

        // Case 2a: Partial migration old=[A], to=[B, O] with zOrder=[A, B] -> to=[A, B, O].
        resetAll();
        FrameLayout oldLayer = new FrameLayout(new Context());
        FrameLayout toLayer = new FrameLayout(new Context());
        NativeViews.focusedOnce = true;
        Host.view.density = 1f;
        MBView.appDensity = 1f;

        NativeViews.layer = oldLayer;
        RecordingView vA = openDeferredView(132, 5);
        Host.main.post(() -> {
            if (!NativeViews.zOrder.contains(vA)) NativeViews.zOrder.add(vA);
            invokeMake(vA, 5);
        });
        NativeViews.place(132, 0, 0, 100, 100, 0, 0, 100, 100, 0, 0, 0, 0, true);
        Host.main.drain();

        NativeViews.layer = toLayer;
        RecordingView vB = openDeferredView(133, 5);
        Host.main.post(() -> {
            if (!NativeViews.zOrder.contains(vB)) NativeViews.zOrder.add(vB);
            invokeMake(vB, 5);
        });
        NativeViews.place(133, 0, 0, 100, 100, 0, 0, 100, 100, 0, 0, 0, 0, true);
        Host.main.drain();

        View overlay2 = new View(toLayer.getContext());
        toLayer.addView(overlay2, new FrameLayout.LayoutParams(100, 100));
        NativeViews.moveTo(toLayer);
        check(toLayer.indexOfChild(vA.clip) == 0
                        && toLayer.indexOfChild(vB.clip) == 1
                        && toLayer.indexOfChild(overlay2) == 2,
                "partial move old=[A], to=[B, O] -> [A, B, O] (A=" + toLayer.indexOfChild(vA.clip)
                        + " B=" + toLayer.indexOfChild(vB.clip) + " O=" + toLayer.indexOfChild(overlay2) + ")");

        // Case 2b: Partial migration old=[B], to=[A, O] with zOrder=[A, B] -> to=[A, B, O].
        FrameLayout oldLayer2 = new FrameLayout(new Context());
        toLayer.removeView(vB.clip);
        oldLayer2.addView(vB.clip, new FrameLayout.LayoutParams(100, 100));
        check(toLayer.indexOfChild(vA.clip) == 0 && toLayer.indexOfChild(overlay2) == 1,
                "setup old=[B], to=[A, O]");
        NativeViews.moveTo(toLayer);
        check(toLayer.indexOfChild(vA.clip) == 0
                        && toLayer.indexOfChild(vB.clip) == 1
                        && toLayer.indexOfChild(overlay2) == 2,
                "partial move old=[B], to=[A, O] -> [A, B, O] (A=" + toLayer.indexOfChild(vA.clip)
                        + " B=" + toLayer.indexOfChild(vB.clip) + " O=" + toLayer.indexOfChild(overlay2) + ")");

        // Case 3: Inverted already-mounted subset to=[B, A, O] with zOrder=[A, B] -> to=[A, B, O].
        toLayer.removeView(vA.clip);
        toLayer.addView(vA.clip, 1, new FrameLayout.LayoutParams(100, 100));
        check(toLayer.indexOfChild(vB.clip) == 0
                        && toLayer.indexOfChild(vA.clip) == 1
                        && toLayer.indexOfChild(overlay2) == 2,
                "setup inverted subset [B, A, O]");
        NativeViews.moveTo(toLayer);
        check(toLayer.indexOfChild(vA.clip) == 0
                        && toLayer.indexOfChild(vB.clip) == 1
                        && toLayer.indexOfChild(overlay2) == 2,
                "moveTo corrects inverted [B, A, O] to [A, B, O] while keeping O on top (A="
                        + toLayer.indexOfChild(vA.clip) + " B=" + toLayer.indexOfChild(vB.clip)
                        + " O=" + toLayer.indexOfChild(overlay2) + ")");

        NativeViews.close(132);
        NativeViews.close(133);
        Host.main.drain();
        NativeViews.latch();
        MBView.drainRetire();
        checkNoLeaks("moveToOverlayAndInverted");
    }

    private static void testDeferredMakePreservesOverlaySibling() {
        // C1: [B, O] mounted while A (earlier in zOrder=[A, B]) waits on focus/cookies; releasing A must insert A
        // before B without bringing B above O.
        resetAll();
        FrameLayout layer = new FrameLayout(new Context());
        NativeViews.layer = layer;
        NativeViews.focusedOnce = false;
        Host.view.density = 1f;
        MBView.appDensity = 1f;

        RecordingView vA = openDeferredView(141, 5);
        RecordingView vB = openDeferredView(142, 2);
        // Simulate open() queueing zOrder=[A, B]: B mounts immediately (already focused path / earlier callback),
        // while A remains deferred until focused().
        NativeViews.zOrder.add(vA);
        NativeViews.zOrder.add(vB);
        NativeViews.place(141, 0, 0, 100, 100, 0, 0, 100, 100, 0, 0, 0, 0, false);
        NativeViews.place(142, 0, 0, 100, 100, 0, 0, 100, 100, 0, 0, 0, 0, true);
        Host.main.post(() -> invokeMake(vB, 2));
        NativeViews.afterFocus.add(() -> invokeMake(vA, 5));
        Host.main.drain();

        final int[] oDowns = {0};
        View overlay = new View(layer.getContext()) {
            @Override
            public boolean onTouchEvent(MotionEvent e) {
                if (e.getActionMasked() == MotionEvent.ACTION_DOWN) oDowns[0]++;
                return true;
            }
        };
        layer.addView(overlay, new FrameLayout.LayoutParams(100, 100));
        check(layer.indexOfChild(vB.clip) == 0 && layer.indexOfChild(overlay) == 1, "C1 setup: [B, O]");
        check(sendDown(layer, 9f, 9f) && oDowns[0] == 1 && vB.webDownCount == 0,
                "C1 before release: O receives DOWN");

        int bBtfBefore = vB.clip.bringToFrontCalls;
        NativeViews.focused();
        Host.main.drain();

        check(vA.clip != null, "C1: deferred A created");
        check(layer.indexOfChild(vA.clip) == 0
                        && layer.indexOfChild(vB.clip) == 1
                        && layer.indexOfChild(overlay) == 2,
                "C1 after deferred make(A): expected [A, B, O] (A=" + layer.indexOfChild(vA.clip)
                        + " B=" + layer.indexOfChild(vB.clip) + " O=" + layer.indexOfChild(overlay) + ")");
        check(vB.clip.bringToFrontCalls == bBtfBefore,
                "C1: deferred make(A) must not call bringToFront on B (calls=" + vB.clip.bringToFrontCalls + ")");
        check(sendDown(layer, 9f, 9f) && oDowns[0] == 2 && vB.webDownCount == 0 && vA.webDownCount == 0,
                "C1 after release: O still receives DOWN above B");
        layer.removeView(overlay);
        check(sendDown(layer, 9f, 9f) && vB.webDownCount == 1 && vA.webDownCount == 0,
                "C1 after removing O: B receives DOWN");

        NativeViews.close(141);
        NativeViews.close(142);
        Host.main.drain();
        NativeViews.latch();
        MBView.drainRetire();
        checkNoLeaks("deferredMakeOverlayC1");

        // C2: Old layer has C (hidden), target layer has [B, O], A is pending with zOrder=[C, A, B].
        // Migrate to target layer -> [C, B, O], then release A -> [C, A, B, O], O keeps receiving DOWN.
        resetAll();
        FrameLayout oldLayer = new FrameLayout(new Context());
        FrameLayout toLayer = new FrameLayout(new Context());
        NativeViews.focusedOnce = false;
        Host.view.density = 1f;
        MBView.appDensity = 1f;

        NativeViews.layer = oldLayer;
        RecordingView vC = openDeferredView(143, 2);
        RecordingView vA2 = openDeferredView(144, 5);
        RecordingView vB2 = openDeferredView(145, 2);
        NativeViews.zOrder.add(vC);
        NativeViews.zOrder.add(vA2);
        NativeViews.zOrder.add(vB2);
        NativeViews.place(143, 0, 0, 100, 100, 0, 0, 100, 100, 0, 0, 0, 0, false);
        NativeViews.place(144, 0, 0, 100, 100, 0, 0, 100, 100, 0, 0, 0, 0, false);
        NativeViews.place(145, 0, 0, 100, 100, 0, 0, 100, 100, 0, 0, 0, 0, true);
        Host.main.post(() -> invokeMake(vC, 2));
        Host.main.drain();

        NativeViews.layer = toLayer;
        Host.main.post(() -> invokeMake(vB2, 2));
        NativeViews.afterFocus.add(() -> invokeMake(vA2, 5));
        Host.main.drain();

        final int[] o2Downs = {0};
        View overlay2 = new View(toLayer.getContext()) {
            @Override
            public boolean onTouchEvent(MotionEvent e) {
                if (e.getActionMasked() == MotionEvent.ACTION_DOWN) o2Downs[0]++;
                return true;
            }
        };
        toLayer.addView(overlay2, new FrameLayout.LayoutParams(100, 100));

        NativeViews.moveTo(toLayer);
        check(toLayer.indexOfChild(vC.clip) == 0
                        && toLayer.indexOfChild(vB2.clip) == 1
                        && toLayer.indexOfChild(overlay2) == 2,
                "C2 after moveTo: [C, B, O]");
        check(sendDown(toLayer, 9f, 9f) && o2Downs[0] == 1 && vB2.webDownCount == 0,
                "C2 before release: O receives DOWN");

        int b2BtfBefore = vB2.clip.bringToFrontCalls;
        NativeViews.focused();
        Host.main.drain();

        check(vA2.clip != null, "C2: deferred A created");
        check(toLayer.indexOfChild(vC.clip) == 0
                        && toLayer.indexOfChild(vA2.clip) == 1
                        && toLayer.indexOfChild(vB2.clip) == 2
                        && toLayer.indexOfChild(overlay2) == 3,
                "C2 after deferred make(A): expected [C, A, B, O] (C=" + toLayer.indexOfChild(vC.clip)
                        + " A=" + toLayer.indexOfChild(vA2.clip)
                        + " B=" + toLayer.indexOfChild(vB2.clip)
                        + " O=" + toLayer.indexOfChild(overlay2) + ")");
        check(vB2.clip.bringToFrontCalls == b2BtfBefore,
                "C2: deferred make(A) must not call bringToFront on B (calls=" + vB2.clip.bringToFrontCalls + ")");
        check(sendDown(toLayer, 9f, 9f) && o2Downs[0] == 2 && vB2.webDownCount == 0,
                "C2 after release: O still receives DOWN");
        toLayer.removeView(overlay2);
        check(sendDown(toLayer, 9f, 9f) && vB2.webDownCount == 1 && vA2.webDownCount == 0 && vC.webDownCount == 0,
                "C2 after removing O: B receives DOWN");

        NativeViews.close(143);
        NativeViews.close(144);
        NativeViews.close(145);
        Host.main.drain();
        NativeViews.latch();
        MBView.drainRetire();
        checkNoLeaks("deferredMakeOverlayC2");
    }

    private static void testMoveToFixesMiddleOverlayInvertedSubset() {
        // D: Preset [B, O, A] with zOrder=[A, B] (A hidden / off-rect / through).
        // moveTo(layer) must demote A below B to produce [A, B, O] instead of lifting B above O.
        for (int mode = 0; mode < 3; mode++) {
            resetAll();
            FrameLayout layer = new FrameLayout(new Context());
            NativeViews.layer = layer;
            NativeViews.focusedOnce = true;
            Host.view.density = 1f;
            MBView.appDensity = 1f;

            RecordingView vA = openDeferredView(151, 5);
            RecordingView vB = openDeferredView(152, 2);
            NativeViews.zOrder.add(vA);
            NativeViews.zOrder.add(vB);
            Host.main.post(() -> {
                invokeMake(vA, 5);
                invokeMake(vB, 2);
            });
            if (mode == 0) {
                NativeViews.place(151, 0, 0, 100, 100, 0, 0, 100, 100, 0, 0, 0, 0, false); // hidden
            } else if (mode == 1) {
                NativeViews.place(151, 200, 200, 100, 100, 200, 200, 300, 300, 0, 0, 0, 0, true); // off-rect
            } else {
                NativeViews.place(151, 0, 0, 100, 100, 0, 0, 100, 100, 0, 0, 0, 0, true); // through
                NativeViews.tell(151, 2, "through");
            }
            NativeViews.place(152, 0, 0, 100, 100, 0, 0, 100, 100, 0, 0, 0, 0, true);
            Host.main.drain();

            final int[] oDowns = {0};
            View overlay = new View(layer.getContext()) {
                @Override
                public boolean onTouchEvent(MotionEvent e) {
                    if (e.getActionMasked() == MotionEvent.ACTION_DOWN) oDowns[0]++;
                    return true;
                }
            };
            // Preset exact order [B, O, A] while zOrder remains [A, B].
            layer.removeView(vA.clip);
            layer.addView(overlay, new FrameLayout.LayoutParams(100, 100));
            layer.addView(vA.clip, new FrameLayout.LayoutParams(100, 100));
            check(layer.indexOfChild(vB.clip) == 0
                            && layer.indexOfChild(overlay) == 1
                            && layer.indexOfChild(vA.clip) == 2,
                    "D(mode=" + mode + ") setup [B, O, A]");
            check(sendDown(layer, 9f, 9f) && oDowns[0] == 1 && vB.webDownCount == 0 && vA.webDownCount == 0,
                    "D(mode=" + mode + ") before moveTo: O receives DOWN");

            NativeViews.moveTo(layer);
            check(layer.indexOfChild(vA.clip) == 0
                            && layer.indexOfChild(vB.clip) == 1
                            && layer.indexOfChild(overlay) == 2,
                    "D(mode=" + mode + ") after moveTo: expected [A, B, O] (A=" + layer.indexOfChild(vA.clip)
                            + " B=" + layer.indexOfChild(vB.clip) + " O=" + layer.indexOfChild(overlay) + ")");
            check(sendDown(layer, 9f, 9f) && oDowns[0] == 2 && vB.webDownCount == 0 && vA.webDownCount == 0,
                    "D(mode=" + mode + ") after moveTo: O still receives DOWN");

            // Idempotence when already ordered [A, B, O]: 0 changes.
            int aBtf = vA.clip.bringToFrontCalls;
            int bBtf = vB.clip.bringToFrontCalls;
            NativeViews.moveTo(layer);
            check(layer.indexOfChild(vA.clip) == 0
                            && layer.indexOfChild(vB.clip) == 1
                            && layer.indexOfChild(overlay) == 2
                            && vA.clip.bringToFrontCalls == aBtf
                            && vB.clip.bringToFrontCalls == bBtf,
                    "D(mode=" + mode + ") second moveTo on ordered [A, B, O] is a no-op");

            // Removing O delivers DOWN to B.
            layer.removeView(overlay);
            check(sendDown(layer, 9f, 9f) && vB.webDownCount == 1 && vA.webDownCount == 0,
                    "D(mode=" + mode + ") after removing O: B receives DOWN");

            NativeViews.close(151);
            NativeViews.close(152);
            Host.main.drain();
            NativeViews.latch();
            MBView.drainRetire();
            checkNoLeaks("moveToMiddleOverlayD" + mode);
        }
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
        testPendingModeAndSlopReplayedBeforePutWithAppDensityFallback();
        testPendingCoversAndClearAcrossAfterFocusAndAfterCookies();
        testPendingRaiseReplayedAfterLayerAddView();
        testCloseBeforeMakeClearsPendingAndBlocksLateTell();
        testMultiSiblingZOrderAndTouchOwnership();
        testDensityRescaleAndSplitFallbackWithTouchFrame();
        testMalformedTellModeAndCoversInputs();
        testRescaleAtomicityWindow();
        testMoveToPreservesOverlaySiblingAndFixesInvertedSubset();
        testDeferredMakePreservesOverlaySibling();
        testMoveToFixesMiddleOverlayInvertedSubset();
        System.out.println("NativeViewsStateTest: ok");
    }
}
