package dev.invar;

import java.util.Arrays;

/** Plain-JVM unit tests for {@link Hvcc}: the same records as apple_stream_ack_test's and linux_stream_test's. */
public final class HvccTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    // A 1x1-ish H.265 Main hvcC (VPS at 28, 24 bytes; SPS at 57, 40 bytes; PPS at 102, 7 bytes).
    private static final byte[] TEST_HVCC = bytes(
            0x01, 0x01, 0x60, 0x00, 0x00, 0x00, 0x90, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1e, 0xf0, 0x00, 0xfc,
            0xfd, 0xf8, 0xf8, 0x00, 0x00, 0x0f, 0x03, 0xa0, 0x00, 0x01, 0x00, 0x18, 0x40, 0x01, 0x0c, 0x01,
            0xff, 0xff, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00,
            0x1e, 0xba, 0x02, 0x40, 0xa1, 0x00, 0x01, 0x00, 0x28, 0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00,
            0x03, 0x00, 0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x1e, 0xa0, 0x20, 0x81, 0x05, 0x96,
            0xea, 0x49, 0x32, 0xbc, 0x05, 0xa0, 0x20, 0x00, 0x00, 0x03, 0x00, 0x20, 0x00, 0x00, 0x03, 0x03,
            0x21, 0xa2, 0x00, 0x01, 0x00, 0x07, 0x44, 0x01, 0xc1, 0x72, 0xb4, 0x22, 0x40);
    private static final int VPS = 28, SPS = 57, PPS = 102;
    private static final int[] ARRAYS = {23, 52, 97};
    // an SEI array (type 39, one 4-byte NAL)
    private static final byte[] SEI = bytes(0x27, 0x00, 0x01, 0x00, 0x04, 0x4e, 0x01, 0x05, 0x80);

    private static byte[] bytes(int... v) {
        byte[] b = new byte[v.length];
        for (int i = 0; i < v.length; i++) b[i] = (byte) v[i];
        return b;
    }

    private static byte[] copy(int n) {
        return Arrays.copyOf(TEST_HVCC, n);
    }

    private static byte[] withSei() {
        byte[] b = copy(TEST_HVCC.length + SEI.length);
        b[22] = 4;
        System.arraycopy(SEI, 0, b, TEST_HVCC.length, SEI.length);
        return b;
    }

    /** The parameter sets of TEST_HVCC, each after a start code. */
    private static void checkCsd(byte[] csd, String msg) {
        check(csd != null && csd.length == 3 * 4 + 24 + 40 + 7, msg + ": 83 bytes");
        int at = 0;
        int[][] sets = {{VPS, 24}, {SPS, 40}, {PPS, 7}};
        for (int[] set : sets) {
            check(csd[at] == 0 && csd[at + 1] == 0 && csd[at + 2] == 0 && csd[at + 3] == 1, msg + ": start code at " + at);
            check(Arrays.equals(Arrays.copyOfRange(csd, at + 4, at + 4 + set[1]),
                    Arrays.copyOfRange(TEST_HVCC, set[0], set[0] + set[1])), msg + ": set at " + set[0]);
            at += 4 + set[1];
        }
    }

    private static void ok(byte[] b, int lengthSize, String msg) {
        check(Hvcc.lengthSize(b) == lengthSize, msg + ": length size");
        check(Hvcc.csd(b) != null, msg + ": csd");
    }

    private static void bad(byte[] b, String msg) {
        check(Hvcc.lengthSize(b) == -1, msg + ": length size -1");
        check(Hvcc.csd(b) == null, msg + ": csd null");
    }

    public static void main(String[] args) {
        // a sound record
        ok(TEST_HVCC, 4, "sound");
        checkCsd(Hvcc.csd(TEST_HVCC), "sound");
        check(Arrays.equals(Hvcc.csd(TEST_HVCC), Hvcc.csd(TEST_HVCC)), "csd made again the same");

        // array_completeness clear (as FFmpeg writes it): one still
        byte[] b = copy(TEST_HVCC.length);
        for (int a : ARRAYS) b[a] &= 0x7f;
        ok(b, 4, "array_completeness 0");
        checkCsd(Hvcc.csd(b), "array_completeness 0");

        // lengthSizeMinusOne 0, 1 and 3 one; 2 not
        for (int m = 0; m < 4; m++) {
            b = copy(TEST_HVCC.length);
            b[21] = (byte) ((b[21] & ~3) | m);
            if (m == 2) bad(b, "lengthSizeMinusOne 2");
            else ok(b, m + 1, "lengthSizeMinusOne " + m);
        }

        // an SEI array after the PPS: checked, one, but not in csd-0
        b = withSei();
        ok(b, 4, "SEI");
        checkCsd(Hvcc.csd(b), "SEI");
        // the SEI NAL itself checked as the sets are: its type the array's, its temporal id non-zero, whole
        b[TEST_HVCC.length + 5] = 0x50;
        bad(b, "SEI type 40 in a type 39 array");
        b = withSei();
        b[TEST_HVCC.length + 6] = 0x00;
        bad(b, "SEI nuh_temporal_id_plus1 0");
        bad(Arrays.copyOf(withSei(), TEST_HVCC.length + SEI.length - 1), "SEI cut short");

        // header: none, empty, short, version
        bad(null, "null");
        bad(new byte[0], "empty");
        bad(copy(22), "22 bytes");
        b = copy(TEST_HVCC.length);
        b[0] = 2;
        bad(b, "version 2");

        // reserved bit 6 of each array
        for (int a : ARRAYS) {
            b = copy(TEST_HVCC.length);
            b[a] |= 0x40;
            bad(b, "reserved bit of array at " + a);
        }

        // an array's header cut short (a fourth array said to be there, none; or only 1 of its 3 bytes)
        b = copy(TEST_HVCC.length + 4);
        b[22] = 4;
        bad(Arrays.copyOf(b, TEST_HVCC.length), "fourth array missing");
        b[TEST_HVCC.length] = 0x27;
        bad(Arrays.copyOf(b, TEST_HVCC.length + 1), "array header cut short");
        // a NAL's length cut short (one of its 2 bytes)
        b[TEST_HVCC.length + 1] = 0x00;
        b[TEST_HVCC.length + 2] = 0x01;
        b[TEST_HVCC.length + 3] = 0x00;
        bad(b, "NAL length cut short");
        // a NAL cut short (the PPS's last byte missing)
        bad(copy(TEST_HVCC.length - 1), "PPS cut short");

        // a NAL of length 0
        b = copy(PPS);
        b[PPS - 2] = 0;
        b[PPS - 1] = 0;
        bad(b, "PPS of length 0");
        // a PPS of its 2-byte header only (the VPS and SPS sound), and of 3 bytes: one
        b = copy(PPS + 3);
        b[PPS - 2] = 0;
        b[PPS - 1] = 2;
        bad(Arrays.copyOf(b, PPS + 2), "PPS of 2 bytes");
        b[PPS - 1] = 3;
        ok(b, 4, "PPS of 3 bytes");
        byte[] csd = Hvcc.csd(b);
        check(csd != null && csd.length == 3 * 4 + 24 + 40 + 3, "PPS of 3 bytes: csd length");

        // forbidden_zero_bit, nuh_temporal_id_plus1 == 0, and a NAL not of its array's type, in each of VPS, SPS and PPS
        int[] nals = {VPS, SPS, PPS};
        for (int i = 0; i < 3; i++) {
            b = copy(TEST_HVCC.length);
            b[nals[i]] |= (byte) 0x80;
            bad(b, "forbidden_zero_bit at " + nals[i]);
            b = copy(TEST_HVCC.length);
            b[nals[i] + 1] &= (byte) ~7;
            bad(b, "nuh_temporal_id_plus1 0 at " + nals[i]);
            b = copy(TEST_HVCC.length);
            b[nals[i]] = (byte) ((b[nals[i]] & 0x81) | (((32 + (i + 1) % 3) & 0x3f) << 1));
            bad(b, "NAL type not its array's at " + nals[i]);
        }

        // three VPS and neither SPS nor PPS: as many sets, not one
        byte[] three = new byte[23 + 3 + 3 * 26];
        System.arraycopy(TEST_HVCC, 0, three, 0, 23);
        three[22] = 1;
        three[23] = (byte) 0xa0;
        three[24] = 0x00;
        three[25] = 0x03;
        for (int i = 0; i < 3; i++) System.arraycopy(TEST_HVCC, VPS - 2, three, 26 + i * 26, 26);
        bad(three, "three VPS");
        // no PPS
        b = copy(97);
        b[22] = 2;
        bad(b, "no PPS");
        // a byte after the last array
        bad(copy(TEST_HVCC.length + 1), "a byte after the last array");

        System.out.println("HvccTest: OK");
    }
}
