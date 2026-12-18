package dev.invar;

/** Match glyph_trim.h: a pixel of room around the ink unless that exceeds the atlas limit. */
final class GlyphTrim {
    private GlyphTrim() {}

    /** Writes width, height, dx, dy. Ignore stale pixels outside the requested scratch region. */
    static byte[] trimAlphaFromStrided(byte[] src, int stride, int pw, int ph, int[] out) {
        int left = pw, right = -1, top = ph, bottom = -1;
        for (int y = 0; y < ph; y++) {
            int row = y * stride, x = 0, last = pw - 1;
            while (x < pw && src[row + x] == 0) x++;
            if (x == pw) continue;
            while (src[row + last] == 0) last--;
            left = Math.min(left, x);
            right = Math.max(right, last);
            top = Math.min(top, y);
            bottom = y;
        }
        if (bottom < 0) {
            out[0] = out[1] = out[2] = out[3] = 0;
            return null;
        }
        int iw = right - left + 1, ih = bottom - top + 1;
        int pad = fits(iw, ih) ? 1 : 0;
        if (pad == 0) {
            left = top = 0;
            iw = pw;
            ih = ph;
        }
        int nw = out[0] = iw + 2 * pad;
        int nh = out[1] = ih + 2 * pad;
        out[2] = left - pad;
        out[3] = top - pad;
        byte[] dst = new byte[nw * nh];
        for (int y = 0; y < ih; y++) {
            System.arraycopy(src, (top + y) * stride + left, dst, (y + pad) * nw + pad, iw);
        }
        return dst;
    }

    static boolean fits(int iw, int ih) {
        return iw + 2 <= 512 && ih + 2 <= 512;
    }

    enum ArgbOutput { NONE, KEEP, COPY }

    /** A scratch bitmap cannot be handed to the atlas, even when the ink already has its border. */
    static ArgbOutput argbOutput(int[] m, int pw, int ph, boolean borrowed) {
        if (m[0] == 0) return ArgbOutput.NONE;
        if (m[1] == 0 || !fits(m[5], m[6])) return borrowed ? ArgbOutput.NONE : ArgbOutput.KEEP;
        if (!borrowed && m[1] == pw && m[2] == ph && m[3] == 1 && m[4] == 1) return ArgbOutput.KEEP;
        return ArgbOutput.COPY;
    }

    /** Writes colour flag, output width/height, ink left/top/width/height. Only masks need bytes. */
    static byte[] inspectAndTrimArgb(int[] argb, int pw, int ph, int[] out) {
        boolean color = false;
        int left = pw, right = -1, top = ph, bottom = -1;
        for (int y = 0; y < ph; y++) {
            for (int x = 0; x < pw; x++) {
                int v = argb[y * pw + x], a = v >>> 24;
                if (a == 0) continue;
                if (!color && a > 64) {
                    int r = (v >>> 16) & 255, g = (v >>> 8) & 255, b = v & 255;
                    color = Math.min(r, Math.min(g, b)) < 224;
                }
                left = Math.min(left, x);
                right = Math.max(right, x);
                top = Math.min(top, y);
                bottom = y;
            }
        }
        out[0] = color ? 1 : 0;
        if (bottom < 0) {
            out[1] = out[2] = out[3] = out[4] = out[5] = out[6] = 0;
            return null;
        }
        out[3] = left;
        out[4] = top;
        int iw = out[5] = right - left + 1, ih = out[6] = bottom - top + 1;
        int pad = fits(iw, ih) ? 1 : 0;
        if (pad == 0) {
            left = top = 0;
            iw = pw;
            ih = ph;
        }
        int nw = out[1] = iw + 2 * pad;
        int nh = out[2] = ih + 2 * pad;
        if (color) return null;
        byte[] dst = new byte[nw * nh];
        for (int y = 0; y < ih; y++) {
            int from = (top + y) * pw + left, to = (y + pad) * nw + pad;
            for (int x = 0; x < iw; x++) dst[to + x] = (byte) (argb[from + x] >>> 24);
        }
        return dst;
    }
}
