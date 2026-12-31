package dev.invar;

import java.nio.ByteBuffer;
import java.util.Arrays;

public final class CameraLumaTest {
    private static void check(boolean ok, String message) {
        if (!ok) throw new AssertionError(message);
    }

    private static void frame(CameraLuma.Frame actual, int width, int height, int... expected) {
        check(actual != null && actual.width == width && actual.height == height, "wrong dimensions");
        byte[] bytes = new byte[expected.length];
        for (int i = 0; i < bytes.length; i++) bytes[i] = (byte) expected[i];
        check(Arrays.equals(actual.data, bytes), "wrong Y bytes: " + Arrays.toString(actual.data));
    }

    private static void planeCopy() {
        // A direct plane with a nonzero position, padded rows, pixel stride two, and no last-row padding.
        ByteBuffer y = ByteBuffer.allocateDirect(14);
        y.put(new byte[] {99, 1, 99, 2, 99, 3, 99, 99, 99, 4, 99, 5, 99, (byte) 255});
        y.position(1);
        frame(CameraLuma.copy(y, 8, 2, 0, 0, 3, 2, 0, 0), 3, 2, 1, 2, 3, 4, 5, 255);
        frame(CameraLuma.copy(y, 8, 2, 0, 0, 3, 2, 90, -1), 2, 3, 4, 1, 5, 2, 255, 3);
        frame(CameraLuma.copy(y, 8, 2, 0, 0, 3, 2, 180, 0), 3, 2, 255, 5, 4, 3, 2, 1);
        frame(CameraLuma.copy(y, 8, 2, 0, 0, 3, 2, 270, 0), 2, 3, 3, 255, 2, 5, 1, 4);
        frame(CameraLuma.copy(y, 8, 2, 1, 1, 2, 1, 0, 20), 2, 1, 5, 255);
        frame(CameraLuma.copy(y, 8, 2, 0, 0, 3, 2, 90, 2), 1, 2, 4, 5);
        frame(CameraLuma.copy(y, 8, 2, 0, 0, 3, 2, 0, 1), 1, 1, 1);
        check(y.position() == 1, "copy advanced the plane position");

        ByteBuffer rows = ByteBuffer.wrap(new byte[] {0, 8, 9, 0, 0, 10, 11});
        rows.position(1);
        frame(CameraLuma.copy(rows, 4, 1, 0, 0, 2, 2, 0, 0), 2, 2, 8, 9, 10, 11);
        check(rows.position() == 1, "row copy advanced the plane position");

        ByteBuffer wide = ByteBuffer.wrap(new byte[] {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12});
        frame(CameraLuma.copy(wide, 4, 1, 0, 0, 4, 3, 0, 2), 2, 2, 1, 3, 5, 7);
        frame(CameraLuma.copy(wide, 4, 1, 0, 0, 4, 3, 90, 3), 2, 3, 9, 5, 10, 6, 11, 7);
        frame(CameraLuma.copy(wide, 4, 1, 0, 0, 4, 3, 180, 2), 2, 2, 12, 10, 8, 6);
        frame(CameraLuma.copy(wide, 4, 1, 0, 0, 4, 3, 270, 3), 2, 3, 4, 8, 3, 7, 2, 6);
        // Verify pixelStride=1 bulk-row path matches pixelStride=2 reference on a DirectByteBuffer with crop & padding.
        ByteBuffer direct = ByteBuffer.allocateDirect(64);
        for (int i = 0; i < 64; i++) direct.put(i, (byte) ((i * 37 + 11) & 0xFF));
        direct.position(3);
        int cw = 5, ch = 4, rs = 7;
        ByteBuffer strided = ByteBuffer.allocateDirect(128);
        for (int r = 0; r < ch + 2; r++) {
            for (int c = 0; c < cw + 2; c++) {
                strided.put((r * rs + c) * 2, direct.get(3 + r * rs + c));
            }
        }
        for (int rot : new int[] {0, 90, 180, 270}) {
            for (int md : new int[] {0, 3, 4}) {
                CameraLuma.Frame a = CameraLuma.copy(direct, rs, 1, 1, 1, cw, ch, rot, md);
                CameraLuma.Frame b = CameraLuma.copy(strided, rs * 2, 2, 1, 1, cw, ch, rot, md);
                check(a != null && b != null && a.width == b.width && a.height == b.height
                        && Arrays.equals(a.data, b.data),
                        "bulk row copy mismatch rot=" + rot + " maxDim=" + md);
            }
        }
        check(direct.position() == 3, "direct bulk copy advanced the plane position");

        y.limit(13);
        check(CameraLuma.copy(y, 8, 2, 0, 0, 3, 2, 0, 0) == null, "accepted truncated plane");
        check(CameraLuma.copy(y, 8, 2, 1, 0, 4, 1, 0, 0) == null, "accepted row overrun");
        check(CameraLuma.copy(y, 8, 2, 0, Integer.MAX_VALUE, 1, Integer.MAX_VALUE, 0, 0) == null,
                "accepted overflowing rows");
        check(CameraLuma.copy(y, 8, Integer.MAX_VALUE, Integer.MAX_VALUE, 0, Integer.MAX_VALUE, 1, 0, 0) == null,
                "accepted overflowing columns");
        check(CameraLuma.copy(y, 8, 2, 0, 0, 3, 2, 45, 0) == null, "accepted unsupported rotation");
    }

    private static void orientation() {
        int[] back = {90, 0, 270, 180}, front = {270, 0, 90, 180};
        for (int i = 0; i < 4; i++) {
            check(CameraLuma.rotation(90, i * 90, false) == back[i], "back sensor orientation");
            check(CameraLuma.rotation(270, i * 90, true) == front[i], "front sensor orientation");
        }

        // A SurfaceTexture matrix with crop, a quarter-turn and a mirror. The upright preview texture
        // applies our rotation to both lenses. The view's existing UV transform supplies the selfie mirror.
        float[] original = {0, 0.75f, 0, 0, 0.5f, 0, 0, 0, 0, 0, 1, 0, 0.25f, 0.125f, 0, 1};
        float[][] topLeft = {{0.25f, 0.125f}, {0.25f, 0.875f}, {0.75f, 0.875f}, {0.75f, 0.125f}};
        float[][] bottomRight = {{0.75f, 0.875f}, {0.75f, 0.125f}, {0.25f, 0.125f}, {0.25f, 0.875f}};
        for (int i = 0; i < 4; i++) {
            float[] matrix = original.clone();
            CameraLuma.orientPreview(matrix, i * 90);
            check(matrix[4] + matrix[12] == topLeft[i][0] && matrix[5] + matrix[13] == topLeft[i][1],
                    "wrong preview top-left corner");
            check(matrix[0] + matrix[12] == bottomRight[i][0] && matrix[1] + matrix[13] == bottomRight[i][1],
                    "wrong preview bottom-right corner");
        }
    }

    private static void lifecycle() {
        CameraLuma slot = new CameraLuma();
        CameraLuma.Frame first = new CameraLuma.Frame(1, 1, new byte[] {1});
        CameraLuma.Frame second = new CameraLuma.Frame(1, 1, new byte[] {2});
        int source = slot.epoch();
        check(slot.pending(source) == null && slot.take() == null, "idle slot is empty");
        check(!slot.publish(source, null, first), "unsolicited frame was accepted");

        slot.request(25);
        CameraLuma.Request superseded = slot.pending(source);
        slot.request(35);
        CameraLuma.Request latest = slot.pending(source);
        check(latest.maxDim == 35, "last request's size wins");
        check(!slot.publish(source, superseded, first), "superseded conversion published");
        check(slot.publish(source, latest, second), "current request could not publish");
        check(slot.pending(source) == null, "completed request remained armed");
        check(slot.take() == second && slot.take() == null, "slot is take-once");

        slot.request(0);
        check(slot.publish(source, slot.pending(source), first), "could not publish unread frame");
        slot.request(16);
        check(slot.take() == null, "new request returned a previously unread frame");
        CameraLuma.Request beforeError = slot.pending(source);
        slot.reset();
        check(!slot.publish(source, beforeError, first) && slot.take() == null, "error accepted old result");
        check(slot.pending(source) == null, "pause/error kept its armed request");

        source = slot.epoch();
        slot.request(0);
        check(slot.publish(source, slot.pending(source), first), "could not prepare camera switch");
        slot.reset();
        check(slot.pending(source) == null && slot.take() == null,
                "switch must discard unread pixels");
        slot.request(0);
        check(slot.pending(source) == null, "old reader claimed a new camera request");
        int reopened = slot.epoch();
        check(slot.publish(reopened, slot.pending(reopened), second), "new reader could not publish");
        slot.reset();
        check(slot.take() == null && slot.pending(reopened) == null, "close must clear the slot");
    }

    private static void requestLimits() {
        CameraLuma slot = new CameraLuma();
        double[] limits = {Double.POSITIVE_INFINITY, 1.0e18, Integer.MAX_VALUE, 640.9, 0.5, 0, -3, Double.NaN};
        int[] expected = {Integer.MAX_VALUE, Integer.MAX_VALUE, Integer.MAX_VALUE, 640, 1, 0, 0, 0};
        for (int i = 0; i < limits.length; i++) {
            slot.request(limits[i]);
            check(slot.pending(slot.epoch()).maxDim == expected[i], "wrong maxDim for " + limits[i]);
        }
    }

    private static void previewGrab() {
        CameraPreview back = new CameraPreview(1920, 1080, 90, false, new CameraPreview.Frames());
        CameraPreview front = new CameraPreview(1920, 1080, 270, true, new CameraPreview.Frames());
        check(front.width == 1080 && front.height == 1920, "preview dimensions are upright");
        check(back.canRead(back, back), "current back preview can be read");
        check(!front.canRead(front, back), "front callback alone cannot read the back texture");
        check(!back.canRead(front, back), "queued back grab cannot read after a switch");
        check(front.canRead(front, front), "front preview can be read after blitting");
        CameraPreview resumed = new CameraPreview(1920, 1080, 270, true, new CameraPreview.Frames());
        check(!resumed.canRead(resumed, front), "reopening the same lens requires a fresh blit");
        check(!resumed.canRead(resumed, null), "lost texture is unavailable");
        check(!front.canRead(null, front), "paused or closed preview is unavailable");
    }

    private static void previewSwitchWithPendingBuffer() {
        CameraPreview.Frames backFrames = new CameraPreview.Frames();
        CameraPreview back = new CameraPreview(1920, 1080, 90, false, backFrames);
        for (int i = 0; i < 7; i++) backFrames.arrive();
        backFrames.consume(back.pendingFrames(backFrames));
        backFrames.arrive();
        check(back.pendingFrames(backFrames) == 1, "old lens has an unconsumed frame");

        CameraPreview.Frames frontFrames = new CameraPreview.Frames();
        CameraPreview front = new CameraPreview(1920, 1080, 270, true, frontFrames);
        check(front.pendingFrames(backFrames) == 0, "new preview must reject old queue notifications");
        check(front.pendingFrames(frontFrames) == 0, "configuration precedes the new lens's first frame");
        check(!front.canRead(front, back), "the old texture cannot be grabbed for the new preview");

        backFrames.arrive();
        check(front.pendingFrames(frontFrames) == 0, "late old notifications cannot wake the new preview");
        frontFrames.arrive();
        check(front.pendingFrames(frontFrames) == 1, "latch may consume the new lens's first frame");
        check(!front.canRead(front, back), "a frame notification by itself does not update the texture");
        frontFrames.consume(front.pendingFrames(frontFrames));
        CameraPreview drawn = front;
        check(front.canRead(front, drawn), "a grab may read the new preview after its first blit");
        check(front.pendingFrames(frontFrames) == 0, "the new lens notification is consumed once");
        check(back.pendingFrames(backFrames) == 2, "latching the new lens does not consume old notifications");
    }

    public static void main(String[] args) {
        planeCopy();
        orientation();
        lifecycle();
        requestLimits();
        previewGrab();
        previewSwitchWithPendingBuffer();
        System.out.println("CameraLumaTest passed");
    }
}
