package dev.invar;

import java.nio.ByteBuffer;

/**
 * Pure-JDK contract tests for {@link NativeViews.Picture}'s ImageReader migration helpers
 * and {@link NativeViews.TouchFrame} skip guards. Run by scripts/check-android-host.sh.
 */
public final class NativeViewsPictureTest {
    private static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what);
    }

    private static boolean near(float a, float b) {
        return Math.abs(a - b) < 1e-6f;
    }

    private static float[] mul(float[] m, float s, float t) {
        return new float[] {
                m[0] * s + m[4] * t + m[12],
                m[1] * s + m[5] * t + m[13],
        };
    }

    private static void testKindRouting() {
        check(!NativeViews.Picture.usesImageReader(1), "Video (kind 1) keeps SurfaceTexture");
        check(NativeViews.Picture.usesImageReader(2), "Page (kind 2) uses ImageReader");
        check(NativeViews.Picture.usesImageReader(3), "Site (kind 3) uses ImageReader");
        check(!NativeViews.Picture.usesImageReader(4), "StreamLayer (kind 4) does not use Picture ImageReader");
        check(NativeViews.Picture.usesImageReader(5), "Browser (kind 5) uses ImageReader");
        check(!NativeViews.Picture.usesImageReader(CameraView.KIND), "CameraView (kind 6) keeps SurfaceTexture");
        check(!NativeViews.Picture.usesImageReader(2, 26), "API 26 Page keeps SurfaceTexture");
        check(!NativeViews.Picture.usesImageReader(3, 28), "API 28 Site keeps SurfaceTexture");
        check(!NativeViews.Picture.usesImageReader(5, 28), "API 28 Browser keeps SurfaceTexture");
        check(NativeViews.Picture.usesImageReader(2, 29), "API 29 Page uses ImageReader");
        check(NativeViews.Picture.usesImageReader(5, 36), "API 36 Browser uses ImageReader");
        check(!NativeViews.Picture.usesImageReader(1, 36), "API 36 Video keeps SurfaceTexture");
        check(!NativeViews.Picture.usesImageReader(CameraView.KIND, 36), "API 36 CameraView keeps SurfaceTexture");
    }

    private static void testImportAction() {
        check(NativeViews.Picture.resolveImportAction(false, true, 1234L) == NativeViews.Picture.IMPORT_BLIT_EGL,
                "valid EGLImage blits via GL_TEXTURE_EXTERNAL_OES");
        check(NativeViews.Picture.resolveImportAction(false, true, 0xb40000000000005aL)
                        == NativeViews.Picture.IMPORT_BLIT_EGL,
                "negative tagged 64-bit EGLImage handle blits via GL_TEXTURE_EXTERNAL_OES");
        check(NativeViews.Picture.resolveImportAction(false, true, 0L) == NativeViews.Picture.IMPORT_TRY_PLANES,
                "per-buffer or GL-bind EGLImage failure falls back to planes");
        check(NativeViews.Picture.resolveImportAction(false, true, -1L)
                        == NativeViews.Picture.IMPORT_TRY_PLANES_SWITCH_CPU,
                "unsupported display switches reader to CPU-readable usage");
        check(NativeViews.Picture.resolveImportAction(false, false, 99L) == NativeViews.Picture.IMPORT_TRY_PLANES,
                "missing HardwareBuffer falls back to planes");
        check(NativeViews.Picture.resolveImportAction(true, true, 99L) == NativeViews.Picture.IMPORT_TRY_PLANES,
                "cpuFallback mode always uses planes");
    }

    private static void testTransformAndCrop() {
        int[] c = new int[4];
        NativeViews.Picture.clampCrop(c, 100, 80, -5, -3, 120, 90);
        check(c[0] == 0 && c[1] == 0 && c[2] == 100 && c[3] == 80, "clampCrop bounds to buffer");
        NativeViews.Picture.clampCrop(c, 100, 80, 40, 40, 40, 40);
        check(c[0] == 0 && c[1] == 0 && c[2] == 100 && c[3] == 80, "empty crop falls back to full buffer");
        NativeViews.Picture.clampCrop(c, 100, 80, 10, 8, 90, 64);
        check(c[0] == 10 && c[1] == 8 && c[2] == 90 && c[3] == 64, "valid sub-crop preserved");

        float[] m = new float[16];
        // Full buffer matches GLConsumer mtxFlipV:
        // blit VS passes (p.x*0.5+0.5, 0.5-p.y*0.5), where p.y=-1 writes tex row 0 (top) with input t=1.0.
        NativeViews.Picture.computeTransform(m, 100, 80, 0, 0, 100, 80);
        float[] topLeft = mul(m, 0f, 1f);
        float[] bottomRight = mul(m, 1f, 0f);
        check(near(topLeft[0], 0f) && near(topLeft[1], 0f),
                "full-buffer top-left samples buffer row 0 (v=0)");
        check(near(bottomRight[0], 1f) && near(bottomRight[1], 1f),
                "full-buffer bottom-right samples buffer bottom (v=1)");

        // Sub-crop maps normalized corners to exact crop boundaries.
        NativeViews.Picture.computeTransform(m, 100, 80, 10, 8, 90, 64);
        float[] cTopLeft = mul(m, 0f, 1f);
        float[] cBottomRight = mul(m, 1f, 0f);
        check(near(cTopLeft[0], 0.1f) && near(cTopLeft[1], 0.1f),
                "sub-crop top-left maps to (cropL/W, cropT/H)");
        check(near(cBottomRight[0], 0.9f) && near(cBottomRight[1], 0.8f),
                "sub-crop bottom-right maps to (cropR/W, cropB/H)");
    }

    private static void testPackPlaneRgba() {
        // 3x2 image with padded rowStride=18 (not 4-byte aligned) and pixelStride=4
        int rowStride = 18;
        ByteBuffer src = ByteBuffer.allocateDirect(rowStride * 3);
        // Put row 0 at y=1, col 1..2 (cropL=1, cropT=1, cw=2, ch=2), including transparent and translucent alpha.
        int[] r0p0 = {11, 22, 33, 0};
        int[] r0p1 = {44, 55, 66, 128};
        int[] r1p0 = {77, 88, 99, 255};
        int[] r1p1 = {120, 130, 140, 255};
        putPx(src, rowStride, 4, 1, 1, r0p0);
        putPx(src, rowStride, 4, 2, 1, r0p1);
        putPx(src, rowStride, 4, 1, 2, r1p0);
        putPx(src, rowStride, 4, 2, 2, r1p1);
        // Shrink src position/limit to verify packPlaneRgba ignores prior slice state.
        src.position(rowStride * 3);
        src.limit(rowStride * 3);

        ByteBuffer packed = NativeViews.Picture.packPlaneRgba(src, rowStride, 4, 1, 1, 2, 2);
        check(packed != null && packed.remaining() == 16, "packed buffer size matches crop");
        checkPx(packed, r0p0, "r0p0");
        checkPx(packed, r0p1, "r0p1");
        checkPx(packed, r1p0, "r1p0");
        checkPx(packed, r1p1, "r1p1");

        // pixelStride=6 path
        ByteBuffer srcWide = ByteBuffer.allocateDirect(20 * 2);
        putPx(srcWide, 20, 6, 0, 0, r0p0);
        putPx(srcWide, 20, 6, 1, 0, r0p1);
        ByteBuffer packedWide = NativeViews.Picture.packPlaneRgba(srcWide, 20, 6, 0, 0, 2, 1);
        check(packedWide != null && packedWide.remaining() == 8, "wide pixelStride packed buffer size");
        checkPx(packedWide, r0p0, "wide r0p0");
        checkPx(packedWide, r0p1, "wide r0p1");

        // Short buffer rejected cleanly
        check(NativeViews.Picture.packPlaneRgba(ByteBuffer.allocateDirect(4), 16, 4, 0, 0, 2, 2) == null,
                "undersized plane buffer returns null");

        // Tightly packed rowStride == cw*4 copies into reusable staging buffer (never aliases src)
        ByteBuffer tight = ByteBuffer.allocateDirect(16);
        putPx(tight, 8, 4, 0, 0, r0p0);
        putPx(tight, 8, 4, 1, 0, r0p1);
        putPx(tight, 8, 4, 0, 1, r1p0);
        putPx(tight, 8, 4, 1, 1, r1p1);
        ByteBuffer reuse = ByteBuffer.allocateDirect(32);
        ByteBuffer staged = NativeViews.Picture.packPlaneRgba(tight, 8, 4, 0, 0, 2, 2, reuse);
        check(staged == reuse && staged != tight && staged.remaining() == 16,
                "tight plane copies into caller reuse buffer without aliasing src");
        checkPx(staged, r0p0, "staged r0p0");
        checkPx(staged, r0p1, "staged r0p1");
        checkPx(staged, r1p0, "staged r1p0");
        checkPx(staged, r1p1, "staged r1p1");
        // Mutating src after staging does not change staged bytes
        tight.put(0, (byte) 0);
        check((staged.get(0) & 0xff) == r0p0[0], "staged buffer detached from source mutations");
    }

    private static void putPx(ByteBuffer b, int rowStride, int pixelStride, int x, int y, int[] rgba) {
        int off = y * rowStride + x * pixelStride;
        for (int i = 0; i < 4; i++) b.put(off + i, (byte) rgba[i]);
    }

    private static void checkPx(ByteBuffer b, int[] want, String label) {
        for (int i = 0; i < 4; i++) {
            int got = b.get() & 0xff;
            check(got == want[i], label + "[" + i + "]=" + got + ", want " + want[i]);
        }
    }

    private static void testSkipTouchDraw() {
        check(NativeViews.Picture.shouldSkipTouchDraw(null), "null view skipped");
        NativeViews.NView video = new NativeViews.NView(1, 1);
        video.picture = new NativeViews.Picture(1, null, false);
        check(NativeViews.Picture.shouldSkipTouchDraw(video), "Video skipped in TouchFrame.draw");

        NativeViews.NView cam = new NativeViews.NView(2, CameraView.KIND);
        cam.picture = new NativeViews.Picture(2, null, false);
        check(NativeViews.Picture.shouldSkipTouchDraw(cam), "CameraView skipped in TouchFrame.draw");

        NativeViews.NView page = new NativeViews.NView(3, 2);
        check(NativeViews.Picture.shouldSkipTouchDraw(page), "null picture skipped");
        page.picture = new NativeViews.Picture(3, null, true);
        check(!NativeViews.Picture.shouldSkipTouchDraw(page), "open Page with picture draws");
        page.closed = true;
        check(NativeViews.Picture.shouldSkipTouchDraw(page), "closed Page skipped");
    }

    private static void testFenceLifecycle() {
        check(NativeViews.Picture.classifyFenceStatus(NativeViews.Picture.GL_ALREADY_SIGNALED_VAL)
                        == NativeViews.Picture.FENCE_RELEASED,
                "GL_ALREADY_SIGNALED releases pending frame");
        check(NativeViews.Picture.classifyFenceStatus(NativeViews.Picture.GL_CONDITION_SATISFIED_VAL)
                        == NativeViews.Picture.FENCE_RELEASED,
                "GL_CONDITION_SATISFIED releases pending frame");
        check(NativeViews.Picture.classifyFenceStatus(NativeViews.Picture.GL_TIMEOUT_EXPIRED_VAL)
                        == NativeViews.Picture.FENCE_PENDING,
                "GL_TIMEOUT_EXPIRED keeps pending frame and reader alive");
        check(NativeViews.Picture.classifyFenceStatus(NativeViews.Picture.GL_WAIT_FAILED_VAL)
                        == NativeViews.Picture.FENCE_FINISH_RELEASE,
                "GL_WAIT_FAILED triggers glFinish before release");
        check(NativeViews.Picture.classifyFenceStatus(0xdead) == NativeViews.Picture.FENCE_FINISH_RELEASE,
                "unexpected fence status triggers glFinish before release");
    }

    private static void testContextGenerationGuard() {
        check(!NativeViews.Picture.canOperateGlHandle(-1, 0), "unrecorded handle generation rejected");
        check(!NativeViews.Picture.canOperateGlHandle(0, 1), "stale context handle skipped after close->lost->retire");
        check(NativeViews.Picture.canOperateGlHandle(0, 0), "matching context 0 operates handle");
        check(NativeViews.Picture.canOperateGlHandle(3, 3), "matching context N operates handle");
    }

    private static void testPublishAndViewDrawnGates() {
        check(NativeViews.Picture.canPublishFrame(false, false, true), "live matching slot publishes");
        check(!NativeViews.Picture.canPublishFrame(true, false, true), "dropped picture never publishes");
        check(!NativeViews.Picture.canPublishFrame(false, true, true), "mid-blit suppressed browser never publishes");
        check(!NativeViews.Picture.canPublishFrame(false, false, false), "superseded slot never publishes");

        check(NativeViews.Picture.canEmitViewDrawn(false, false, false, false), "live view emits VIEWDRAWN");
        check(!NativeViews.Picture.canEmitViewDrawn(true, false, false, false), "dropped picture blocks VIEWDRAWN");
        check(!NativeViews.Picture.canEmitViewDrawn(false, true, false, false), "suppressed picture blocks VIEWDRAWN");
        check(!NativeViews.Picture.canEmitViewDrawn(false, false, true, false), "closed view blocks VIEWDRAWN");
        check(!NativeViews.Picture.canEmitViewDrawn(false, false, false, true), "refused browser blocks VIEWDRAWN");
    }

    private static void testCpuFallbackAndApiGates() {
        check(NativeViews.Picture.shouldUseCpuReader(27, false), "API 27 forces CPU reader");
        check(NativeViews.Picture.shouldUseCpuReader(28, false), "API 28 forces CPU reader");
        check(!NativeViews.Picture.shouldUseCpuReader(29, false), "API 29 allows GPU reader");
        check(NativeViews.Picture.shouldUseCpuReader(36, true), "persisted cpuFallback forces CPU reader");

        check(!NativeViews.Picture.canUseHardwareBuffer(27, false, false), "API 27 never calls getHardwareBuffer");
        check(NativeViews.Picture.canUseHardwareBuffer(28, false, false), "API 28+ GPU slot may call getHardwareBuffer");
        check(!NativeViews.Picture.canUseHardwareBuffer(36, true, false), "cpuFallback skips getHardwareBuffer");
        check(!NativeViews.Picture.canUseHardwareBuffer(36, false, true), "CPU slot skips getHardwareBuffer");

        check(NativeViews.Picture.shouldRebuildForCpu(false, false, false), "GPU slot failure triggers CPU rebuild");
        check(!NativeViews.Picture.shouldRebuildForCpu(true, false, false), "successful frame does not rebuild");
        check(!NativeViews.Picture.shouldRebuildForCpu(false, true, false), "CPU slot failure does not loop rebuild");
        check(!NativeViews.Picture.shouldRebuildForCpu(false, false, true), "existing cpuFallback does not re-post");
        check(!NativeViews.Picture.shouldRebuildForCpu(false, false, false, true, 1),
                "single transient 0 import failure does not permanently lock cpuFallback");
        check(!NativeViews.Picture.shouldRebuildForCpu(false, false, false, true,
                NativeViews.Picture.GPU_IMPORT_FAIL_LIMIT - 1),
                "below fail limit does not lock cpuFallback");
        check(NativeViews.Picture.shouldRebuildForCpu(false, false, false, true,
                NativeViews.Picture.GPU_IMPORT_FAIL_LIMIT),
                "repeated transient 0 import failures trigger cpuFallback");
    }

    private static void testFramebufferAndAlphaContract() {
        check(NativeViews.Picture.isFramebufferComplete(0x8cd5, 0x8cd5), "complete framebuffer passes");
        check(!NativeViews.Picture.isFramebufferComplete(0x8cd6, 0x8cd5), "incomplete framebuffer rejected");
        check(NativeViews.Picture.READER_BLIT_FS.contains("o = texture(u_t, v_uv);"),
                "EGL blit shader preserves premultiplied alpha matching CPU planes");
        check(!NativeViews.Picture.READER_BLIT_FS.contains("1.0);"),
                "EGL blit shader must not force opaque alpha 1.0");
    }

    public static void main(String[] args) {
        testKindRouting();
        testImportAction();
        testTransformAndCrop();
        testPackPlaneRgba();
        testSkipTouchDraw();
        testFenceLifecycle();
        testContextGenerationGuard();
        testPublishAndViewDrawnGates();
        testCpuFallbackAndApiGates();
        testFramebufferAndAlphaContract();
        System.out.println("NativeViewsPictureTest: ok");
    }
}
