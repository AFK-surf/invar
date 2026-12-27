package dev.invar;

import android.graphics.SurfaceTexture;
import android.opengl.GLES30;

final class Streams {
    static int plainCalls;
    static int externalCalls;
    static int blitLostCalls;
    static int blitFrameCalls;

    static void reset() {
        plainCalls = 0;
        externalCalls = 0;
        blitLostCalls = 0;
        blitFrameCalls = 0;
    }

    static void blitLost() {
        blitLostCalls++;
    }

    static int plain(int tex, int w, int h) {
        plainCalls++;
        if (tex != 0) return tex;
        return GLES30.allocTextureForCurrentCtx();
    }

    static int external() {
        externalCalls++;
        return GLES30.allocTextureForCurrentCtx();
    }

    static void blitFrame(SurfaceTexture st, int ext, int tex, int w, int h) {
        blitFrameCalls++;
    }

    static void blitFrame(SurfaceTexture st, int ext, int tex, int w, int h, int rotation) {
        blitFrameCalls++;
    }
}
