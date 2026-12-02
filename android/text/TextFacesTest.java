package dev.invar;

import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/**
 * Pure-JDK unit tests for {@link TextFaces}: the 32 face slots, the faces tried out and which face a style is set in,
 * held to hostapi's constants and the Apple and Windows hosts' face slots. Run from the repository root via
 * {@code scripts/check-android-host.sh}.
 */
public final class TextFacesTest {
    private static int failed;

    private static void check(boolean ok, String what) {
        if (ok) return;
        failed++;
        StackTraceElement at = new Throwable().getStackTrace()[1];
        System.err.println("TextFacesTest.java:" + at.getLineNumber() + ": failed: " + what);
    }

    /** Which slots have fonts given, as a bit set. */
    private static TextFaces.Given given(int... slots) {
        long bits = 0;
        for (int f : slots) bits |= 1L << f;
        final long b = bits;
        return f -> f >= 0 && f < 64 && (b & (1L << f)) != 0;
    }

    private static int named(int f) {
        return f << 8;
    }

    /** 1. Five face bits: slots 0 to 31 round-trip, the bits above and below never read as a slot. */
    static void slotBits() {
        check(TextFaces.FACES == 32, "FACES == 32: " + TextFaces.FACES);
        check(TextFaces.FACE_TRY == 7, "FACE_TRY == 7: " + TextFaces.FACE_TRY);
        check(TextFaces.FACE_BITS == 0x1F00, "FACE_BITS == 0x1F00: 0x" + Integer.toHexString(TextFaces.FACE_BITS));
        for (int f = 0; f < 32; f++) {
            check(TextFaces.slotOf(named(f)) == f, "slot " + f + " round-trips");
            // (every other style bit set beside it: italic, mono, serif, no ligatures, words, tabular, proportional,
            // diagonal fractions, and bits past the face's)
            int noisy = named(f) | 0xFF | 0x7FFFE000;
            check(TextFaces.slotOf(noisy) == f, "slot " + f + " read through the other style bits");
        }
        check(TextFaces.slotOf(named(32)) == 0, "bit 13 is not a face bit");
        check(TextFaces.slotOf(0xFF) == 0, "bits 0..7 name no face");
        // (the masks of before: slot 17 read as 1, 31 as 15)
        check(TextFaces.slotOf(named(17)) != 1 && TextFaces.slotOf(named(31)) != 15, "slots past 15 not truncated");
    }

    /** 2. The typeface key's style bits: the five face bits, italic, mono, serif, words; no paint feature. */
    static void typefaceStyle() {
        int t = TextFaces.TYPEFACE_STYLE;
        check(t == 0x1F17, "TYPEFACE_STYLE == 0x1F17: 0x" + Integer.toHexString(t));
        check((t & TextFaces.FACE_BITS) == TextFaces.FACE_BITS, "every face bit chooses the typeface");
        for (int bit : new int[] {1, 2, 4, 16}) check((t & bit) != 0, "style bit " + bit + " chooses the typeface");
        for (int bit : new int[] {8, 32, 64, 128}) check((t & bit) == 0, "paint feature bit " + bit + " does not");
        // (faces 17 and 1, 31 and 15: their typeface keys apart)
        check((named(17) & t) != (named(1) & t) && (named(31) & t) != (named(15) & t), "slots past 15 keyed apart");
    }

    /** 3. Slots faces are given to, and the faces tried out (7 to 31), whose change is their own. */
    static void slotsAndTry() {
        check(!TextFaces.isSlot(0) && !TextFaces.isSlot(-1) && !TextFaces.isSlot(32), "0, -1 and 32 are no slots");
        for (int f = 1; f < 32; f++) check(TextFaces.isSlot(f), "slot " + f);
        for (int f = -1; f <= 33; f++) {
            boolean want = f >= 7 && f <= 31;
            check(TextFaces.isTry(f) == want, "isTry(" + f + ") == " + want);
        }
    }

    /** 4. The face a style is set in, as apple_text.m and win_text.cpp face_id choose it. */
    static void faceId() {
        TextFaces.Given none = given();
        TextFaces.Given all = given(1, 2, 3, 4, 5, 6, 7, 16, 17, 30, 31);
        // a face named: it where given, else none (the system's), whatever the other bits say
        for (int f = 1; f < 32; f++) {
            check(TextFaces.faceId(named(f), given(f)) == f, "named " + f + " given");
            check(TextFaces.faceId(named(f) | 2 | 4 | 16, given(f, 1, 2, 3)) == f, "named " + f + " wins over the rest");
            check(TextFaces.faceId(named(f), given()) == 0, "named " + f + " not given: none");
            if (f > 3) check(TextFaces.faceId(named(f), given(1, 2, 3)) == 0, "named " + f + " not given: no fallback");
        }
        // (hostapi face_sys_default 31, and a face tried out past 15: not slot 15's or slot 1's)
        check(TextFaces.faceId(named(31), given(15, 31)) == 31, "face 31 is set in 31, not 15");
        check(TextFaces.faceId(named(17), given(1, 17)) == 17, "face 17 is set in 17, not 1");
        check(TextFaces.faceId(named(31), given(15)) == 0, "face 31 not given is not set in 15");
        // code's
        check(TextFaces.faceId(2, all) == 3, "mono: code's face");
        check(TextFaces.faceId(2, given(1, 2)) == 0, "mono without code's face: none");
        check(TextFaces.faceId(2 | 4 | 16, all) == 3, "mono wins over serif and words");
        // the serif face's is the system's, before what people wrote's (Apple, Windows)
        check(TextFaces.faceId(4, all) == 0, "serif: the system's");
        check(TextFaces.faceId(4 | 16, all) == 0, "serif with words: the system's serif, not words' face 2");
        // what people wrote's, else the app's words'
        check(TextFaces.faceId(16, all) == 2, "words: face 2");
        check(TextFaces.faceId(16, given(1)) == 1, "words without face 2: the app's words'");
        check(TextFaces.faceId(16, none) == 0, "words, nothing given: none");
        check(TextFaces.faceId(0, all) == 1, "plain: the app's words'");
        check(TextFaces.faceId(0, none) == 0, "plain, nothing given: none");
        // italic and the paint features never move the face
        for (int extra : new int[] {1, 8, 32, 64, 128, 1 | 8 | 32 | 64 | 128}) {
            for (int style : new int[] {0, 2, 4, 16, 4 | 16, named(9), named(31)}) {
                check(TextFaces.faceId(style | extra, all) == TextFaces.faceId(style, all),
                        "style 0x" + Integer.toHexString(style) + " with 0x" + Integer.toHexString(extra));
            }
        }
    }

    private static String read(String path) throws IOException {
        Path p = Paths.get(path);
        check(Files.isRegularFile(p), path + " found (run from the repository root)");
        return Files.isRegularFile(p) ? new String(Files.readAllBytes(p), StandardCharsets.UTF_8) : "";
    }

    private static int pionInt(String src, String name) {
        Matcher m = Pattern.compile("pub let " + name + " : Int = ([0-9]+)( << ([0-9]+))?").matcher(src);
        if (!m.find()) return -1;
        int v = Integer.parseInt(m.group(1));
        return m.group(3) != null ? v << Integer.parseInt(m.group(3)) : v;
    }

    /** 5. The same slots as hostapi says (faces_most, face_try, style_face_bits) and Apple's and Windows' hosts use. */
    static void parityWithHostapiAndHosts() throws IOException {
        String consts = read("packages/hostapi/src/00_init_order.pion");
        String ext = read("packages/hostapi/src/invar_ext.pion");
        check(pionInt(consts, "faces_most") == TextFaces.FACES, "hostapi faces_most == FACES");
        check(pionInt(consts, "face_try") == TextFaces.FACE_TRY, "hostapi face_try == FACE_TRY");
        check(pionInt(consts, "style_face_bits") == TextFaces.FACE_BITS, "hostapi style_face_bits == FACE_BITS");
        int sys = pionInt(consts, "face_sys_default");
        check(TextFaces.isSlot(sys) && TextFaces.slotOf(named(sys)) == sys, "hostapi face_sys_default is a slot: " + sys);
        for (String bit : new String[] {"style_italic", "style_mono", "style_serif", "style_words"}) {
            int v = pionInt(consts, bit);
            check(v > 0 && (TextFaces.TYPEFACE_STYLE & v) == v, "hostapi " + bit + " chooses the typeface");
        }
        for (String bit : new String[] {"style_no_ligatures", "style_tabular", "style_proportional"}) {
            int v = pionInt(consts, bit);
            check(v > 0 && (TextFaces.TYPEFACE_STYLE & v) == 0, "hostapi " + bit + " is a paint feature");
        }
        int frac = pionInt(ext, "style_diagonal_fractions");
        check(frac > 0 && (TextFaces.TYPEFACE_STYLE & frac) == 0 && (TextFaces.FACE_BITS & frac) == 0,
                "hostapi style_diagonal_fractions is a paint feature below the face bits");
        for (String host : new String[] {"packages/host/native/apple_text.m", "packages/host/native/win_text.cpp"}) {
            String src = read(host);
            check(src.contains("#define MB_FACE_TRY " + TextFaces.FACE_TRY), host + " MB_FACE_TRY == FACE_TRY");
            check(src.contains("int f = (style >> 8) & " + (TextFaces.FACES - 1) + ";"), host + " face_id reads five bits");
        }
    }

    public static void main(String[] args) throws IOException {
        slotBits();
        typefaceStyle();
        slotsAndTry();
        faceId();
        parityWithHostapiAndHosts();
        if (failed > 0) {
            System.err.println("TextFacesTest: " + failed + " failed");
            System.exit(1);
        }
        System.out.println("TextFacesTest: ok");
    }
}
