package dev.invar;

import java.util.Arrays;

public final class HighTextContrastTest {
    private static void check(boolean ok, String message) {
        if (!ok) throw new AssertionError(message);
    }

    private static void edges() {
        int w = 5, h = 4, stride = 8;
        byte[] alpha = new byte[stride * (h + 1)];
        Arrays.fill(alpha, (byte) 255);
        for (int y = 0; y < h; y++) Arrays.fill(alpha, y * stride, y * stride + w, (byte) 0);
        check(!HighTextContrast.mayBeOutlined(alpha, stride, w, h), "ignore stale columns and rows");
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                boolean edge = x == 0 || y == 0 || x == w - 1 || y == h - 1;
                for (int a : new int[] {127, 128, 255}) {
                    alpha[y * stride + x] = (byte) a;
                    boolean want = edge && a >= 128;
                    check(HighTextContrast.mayBeOutlined(alpha, stride, w, h) == want, "alpha edge");
                    int[] px = new int[w * h + 1];
                    px[y * w + x] = a << 24;
                    px[w * h] = 0xff000000;
                    check(HighTextContrast.removeOutline(px, w, h, false) == want, "black edge");
                    check(px[w * h] == 0xff000000, "leave scratch tail alone");
                }
                alpha[y * stride + x] = 0;
            }
        }
    }

    private static void masks() {
        int w = 9, h = 6;
        int[] px = new int[w * h + 1], m = new int[8];
        byte[] want = {
                0, 0, 0, 0, 0,
                0, 1, -1, -128, 0,
                0, 64, 0, 64, 0,
                0, 0, 0, 0, 0
        };
        for (boolean plain : new boolean[] {true, false}) {
            for (boolean outline : new boolean[] {true, false, false, true, true, false}) {
                Arrays.fill(px, outline ? 0xff000000 : 0);
                px[2 * w + 3] = outline ? 0xff010101 : 0x01ffffff;
                px[2 * w + 4] = 0xffffffff;
                px[2 * w + 5] = outline ? 0xff808080 : 0x80ffffff;
                px[3 * w + 3] = 0x40ffffff;
                px[3 * w + 5] = outline ? 0x807f7f7f : 0x40ffffff; // 128 * 127 / 255 rounds up to 64
                px[w * h] = 0xff123456;
                check(HighTextContrast.removeOutline(px, w, h, plain) == outline, "current draw decides");
                check(px[w * h] == 0xff123456, "never convert a stale pixel");
                byte[] mask = GlyphTrim.inspectAndTrimArgb(px, w, h, m);
                check(Arrays.equals(mask, want), "coverage including faint edges and rounded grey");
                check(m[0] == 0 && m[1] == 5 && m[2] == 4, "monochrome, padded size");
                check(m[3] == 3 && m[4] == 2 && m[5] == 3 && m[6] == 2, "tight ink bounds");
            }
            Arrays.fill(px, 0xff000000);
            check(HighTextContrast.removeOutline(px, w, h, plain), "outline alone");
            check(GlyphTrim.inspectAndTrimArgb(px, w, h, m) == null, "no white ink");
            for (int i = 0; i < 7; i++) check(m[i] == 0, "clear empty glyph metrics");
        }
    }

    private static void pictures() {
        int[] picture = {0, 0, 0, 0, 0, 0xff000000, 0xffee9922, 0, 0, 0, 0, 0};
        for (int edge : new int[] {0, 0x7f000000, 0xff010101, 0xffffffff}) {
            picture[1] = edge;
            int[] px = picture.clone();
            check(!HighTextContrast.removeOutline(px, 4, 3, false), "colour glyph");
            check(Arrays.equals(px, picture), "preserve colour with black inside the glyph");
        }
        // The colour channels of an antialiased white stroke can differ. The edge decides.
        int[] outlined = {0, 0x80000000, 0, 0, 0xff817f80, 0, 0, 0, 0};
        check(HighTextContrast.removeOutline(outlined, 3, 3, false), "a possible colour glyph with an outline");
        check(outlined[4] == 0x81ffffff, "use red coverage despite differences in green and blue");
        int[] grey = {0, 0xff010101, 0, 0, 0xff000000, 0, 0, 0, 0};
        int[] copy = grey.clone();
        check(!HighTextContrast.removeOutline(copy, 3, 3, false), "only pure black in the margin counts");
        check(Arrays.equals(copy, grey), "grey picture");
    }

    public static void main(String[] args) {
        edges();
        masks();
        pictures();
        System.out.println("HighTextContrastTest: ok");
    }
}
