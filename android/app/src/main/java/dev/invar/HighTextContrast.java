package dev.invar;

/** Canvas can outline white text in black even when the current profile has no high contrast setting. */
final class HighTextContrast {
    private HighTextContrast() {}

    // MBText leaves one pixel around the measured ink. A strong edge there is worth checking in colour.
    private static final int STRONG = 128;

    static boolean mayBeOutlined(byte[] alpha, int stride, int w, int h) {
        for (int x = 0, last = (h - 1) * stride; x < w; x++) {
            if ((alpha[x] & 255) >= STRONG || (alpha[last + x] & 255) >= STRONG) return true;
        }
        for (int row = stride; row < (h - 1) * stride; row += stride) {
            if ((alpha[row] & 255) >= STRONG || (alpha[row + w - 1] & 255) >= STRONG) return true;
        }
        return false;
    }

    private static boolean black(int pixel) {
        return (pixel >>> 24) >= STRONG && (pixel & 0xffffff) == 0;
    }

    private static boolean blackEdge(int[] px, int w, int h) {
        for (int x = 0, last = (h - 1) * w; x < w; x++) {
            if (black(px[x]) || black(px[last + x])) return true;
        }
        for (int row = w; row < (h - 1) * w; row += w) {
            if (black(px[row]) || black(px[row + w - 1])) return true;
        }
        return false;
    }

    /** Restore white ink over transparency in the active rectangle of Bitmap.getPixels' straight ARGB. */
    static boolean removeOutline(int[] px, int w, int h, boolean plain) {
        boolean outlined = blackEdge(px, w, h);
        int n = w * h;
        if (!outlined && !plain) return false;
        for (int i = 0; i < n; i++) {
            int v = px[i], a = v >>> 24;
            // Black contributes no red. Premultiply again to recover coverage even along translucent edges.
            if (outlined) a = (((v >>> 16) & 255) * a + 127) / 255;
            px[i] = (a << 24) | 0xffffff;
        }
        return outlined;
    }
}
