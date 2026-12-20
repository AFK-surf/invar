package dev.invar;

/**
 * An ISO/IEC 14496-15 8.3.3 HEVCDecoderConfigurationRecord (hvcC), read whole: the same checks as Linux's
 * hvcc_valid, Windows' hvcc_read and Apple's mb_apple_hvcc_parse. Version 1, lengthSizeMinusOne not 2, reserved
 * bit 6 of each array clear (array_completeness either way), each NAL whole and at least its 2-byte header plus one
 * byte, forbidden_zero_bit clear, nuh_temporal_id_plus1 non-zero (ITU-T H.265 7.4.2.2), its type its array's,
 * a VPS, an SPS and a PPS, and nothing after the last array.
 * Free of Android SDK dependencies so it can be compiled and tested directly on any JVM.
 */
final class Hvcc {
    private Hvcc() {}

    /** The record's NAL length size (1, 2 or 4), -1 when it is not one. */
    static int lengthSize(byte[] b) {
        return walk(b, null) < 0 ? -1 : (b[21] & 3) + 1;
    }

    /** The record's parameter sets (VPS, SPS, PPS) in its order, each after a start code (csd-0); null when it is not one. */
    static byte[] csd(byte[] b) {
        int n = walk(b, null);
        if (n < 0) return null;
        byte[] out = new byte[n];
        walk(b, out);
        return out;
    }

    /** Checks the record; the bytes of its parameter sets after start codes (written to out when given), -1 when it is not one. */
    private static int walk(byte[] b, byte[] out) {
        if (b == null || b.length < 23 || b[0] != 1) return -1;
        if ((b[21] & 3) + 1 == 3) return -1;
        int arrays = b[22] & 0xff, at = 23, seen = 0, outBytes = 0;
        for (int a = 0; a < arrays; a++) {
            if (at + 3 > b.length || (b[at] & 0x40) != 0) return -1;
            int type = b[at] & 0x3f;
            int units = ((b[at + 1] & 0xff) << 8) | (b[at + 2] & 0xff);
            at += 3;
            for (int i = 0; i < units; i++) {
                if (at + 2 > b.length) return -1;
                int len = ((b[at] & 0xff) << 8) | (b[at + 1] & 0xff);
                at += 2;
                if (len < 3 || len > b.length - at) return -1;
                if ((b[at] & 0x80) != 0 || (b[at + 1] & 7) == 0) return -1;
                if ((((b[at] & 0xff) >>> 1) & 0x3f) != type) return -1;
                if (type >= 32 && type <= 34) {
                    seen |= 1 << (type - 32);
                    if (outBytes > Integer.MAX_VALUE - 4 - len) return -1;
                    if (out != null) {
                        out[outBytes + 3] = 1;
                        System.arraycopy(b, at, out, outBytes + 4, len);
                    }
                    outBytes += 4 + len;
                }
                at += len;
            }
        }
        return at == b.length && seen == 7 ? outBytes : -1;
    }
}
