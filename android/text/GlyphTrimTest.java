package dev.invar;

import dev.invar.GlyphTrim.ArgbOutput;
import java.util.Arrays;
import java.util.Random;

/** Compare both paths with the original separate colour check, packed copy and crop. */
public final class GlyphTrimTest {
    private static int cases;

    private static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError("case " + cases + ": " + what);
    }

    private static boolean isColor(int[] pixels) {
        for (int v : pixels) {
            if ((v >>> 24) > 64 && ((v & 255) < 224 || ((v >>> 8) & 255) < 224
                    || ((v >>> 16) & 255) < 224)) return true;
        }
        return false;
    }

    private static void compare(int[] pixels, int w, int h, int stride) {
        cases++;
        byte[] src = new byte[stride * (h + 1)];
        Arrays.fill(src, (byte) 255);
        for (int i = 0; i < pixels.length; i++) src[i / w * stride + i % w] = (byte) (pixels[i] >>> 24);
        byte[] packed = new byte[w * h];
        for (int y = 0; y < h; y++) System.arraycopy(src, y * stride, packed, y * w, w);
        int l = w, t = h, r = -1, b = -1;
        for (int i = 0; i < packed.length; i++) {
            if (packed[i] == 0) continue;
            l = Math.min(l, i % w);
            r = Math.max(r, i % w);
            t = Math.min(t, i / w);
            b = Math.max(b, i / w);
        }
        int nw = 0, nh = 0, dx = 0, dy = 0;
        byte[] expected = null;
        if (b >= 0) {
            nw = r - l + 3;
            nh = b - t + 3;
            if ((nw == w && nh == h && l == 1 && t == 1) || nw > 512 || nh > 512) {
                nw = w;
                nh = h;
                expected = packed;
            } else {
                expected = new byte[nw * nh];
                for (int y = t; y <= b; y++) {
                    System.arraycopy(packed, y * w + l, expected, (y - t + 1) * nw + 1, r - l + 1);
                }
                dx = l - 1;
                dy = t - 1;
            }
        }
        int[] m = new int[8];
        Arrays.fill(m, -1);
        byte[] alpha = GlyphTrim.trimAlphaFromStrided(src, stride, w, h, m);
        check(Arrays.equals(expected, alpha), "mask bytes");
        check(m[0] == nw && m[1] == nh && m[2] == dx && m[3] == dy, "mask metrics");
        boolean color = isColor(pixels);
        byte[] mask = GlyphTrim.inspectAndTrimArgb(pixels, w, h, m);
        check(m[0] == (color ? 1 : 0) && m[1] == nw && m[2] == nh, "colour and dimensions");
        check(Arrays.equals(color ? null : expected, mask), "ARGB mask bytes");
        boolean padded = b >= 0 && r - l + 3 <= 512 && b - t + 3 <= 512;
        boolean unchanged = nw == w && nh == h && dx == 0 && dy == 0;
        check(GlyphTrim.argbOutput(m, w, h, true) == (color && padded ? ArgbOutput.COPY : ArgbOutput.NONE),
                "borrowed bitmap");
        ArgbOutput owned = !color ? ArgbOutput.NONE : unchanged ? ArgbOutput.KEEP : ArgbOutput.COPY;
        check(GlyphTrim.argbOutput(m, w, h, false) == owned, "owned bitmap");
        if (b >= 0) {
            check(m[3] == l && m[4] == t && m[5] == r - l + 1 && m[6] == b - t + 1, "ink rectangle");
            boolean fits = GlyphTrim.fits(m[5], m[6]);
            check((fits ? m[3] - 1 : 0) == dx && (fits ? m[4] - 1 : 0) == dy, "ARGB offset");
        }
    }

    public static void main(String[] args) {
        int[] emptyColor = {1, 0, 0, 0, 0, 0, 0};
        check(GlyphTrim.argbOutput(emptyColor, 4, 3, true) == ArgbOutput.NONE, "empty borrowed colour");
        check(GlyphTrim.argbOutput(emptyColor, 4, 3, false) == ArgbOutput.KEEP, "empty owned colour");
        compare(new int[12], 4, 3, 8);
        for (int v : new int[] {0x00ffffff, 0x01000000, 0x40000000, 0x41dfffff, 0xffe0e0e0, 0xffffffff, 0xffff9900}) {
            compare(new int[] {v}, 1, 1, 4);
            compare(new int[] {0, 0, 0, 0, v, 0, 0, 0, 0}, 3, 3, 3);
            for (int side : new int[] {510, 511, 512}) {
                int[] pixels = new int[side * 4];
                pixels[0] = pixels[pixels.length - 1] = v;
                compare(pixels, side, 4, side + 5);
                compare(pixels, 4, side, 4);
            }
        }
        Random random = new Random(94);
        for (int n = 0; n < 4000; n++) {
            int w = random.nextInt(120) + 1, h = random.nextInt(120) + 1;
            int[] pixels = new int[w * h];
            int count = random.nextInt(pixels.length + 1);
            for (int i = 0; i < count; i++) {
                int v = random.nextInt();
                pixels[random.nextInt(pixels.length)] = n % 2 == 0 ? v : v | 0x00ffffff;
            }
            compare(pixels, w, h, w + random.nextInt(16));
        }
        System.out.println("GlyphTrimTest: " + cases + " cases ok");
    }
}
