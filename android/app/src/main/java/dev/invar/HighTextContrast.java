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

    /**
     * Android can outline just the mark or symbol in a cluster such as U+1F6AC U+20E0 or U+1F468 U+200D U+2708.
     * Keep the whole picture when the cluster suggests emoji presentation.
     */
    static boolean emojiWithMore(String cluster) {
        boolean emoji = false;
        int count = 0;
        for (int i = 0; i < cluster.length(); ) {
            int c = cluster.codePointAt(i);
            if (c == 0xFE0E) return false; // asked for as text
            if (c == 0xFE0F || (c >= 0x1F000 && c <= 0x1FAFF)) emoji = true;
            i += Character.charCount(c);
            count++;
        }
        return emoji && count > 1;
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

    /** A slanted picture's own black can reach the margin. Ignore faint fringe pixels and small rounding differences. */
    private static boolean coloured(int[] px, int n) {
        for (int i = 0; i < n; i++) {
            int v = px[i];
            if ((v >>> 24) < 64) continue;
            int r = (v >>> 16) & 255, g = (v >>> 8) & 255, b = v & 255;
            if (Math.max(r, Math.max(g, b)) - Math.min(r, Math.min(g, b)) > 16) return true;
        }
        return false;
    }

    /** Restore white ink over transparency in the active rectangle of Bitmap.getPixels' straight ARGB. */
    static boolean removeOutline(int[] px, int w, int h, boolean plain) {
        boolean outlined = blackEdge(px, w, h);
        int n = w * h;
        if (!plain && (!outlined || coloured(px, n))) return false;
        for (int i = 0; i < n; i++) {
            int v = px[i], a = v >>> 24;
            // Black contributes no red. Premultiply again to recover coverage even along translucent edges.
            if (outlined) a = (((v >>> 16) & 255) * a + 127) / 255;
            px[i] = (a << 24) | 0xffffff;
        }
        return outlined;
    }
}
