package dev.invar;

import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.util.HashMap;
import java.util.concurrent.ConcurrentHashMap;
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

    /** 5. The keys a paint and a typeface are kept by name the slot of their style, past the size, weight and generation. */
    static void keySlots() {
        for (int f = 0; f < 32; f++) {
            for (int extra : new int[] {0, 1, 2, 4, 8, 16, 32, 64, 128, 0xFF}) {
                int style = named(f) | extra;
                for (float size : new float[] {1f, 17f, 44.5f, -3f, Float.MAX_VALUE}) {
                    for (int weight : new int[] {0, 100, 400, 700, 1000, 0xFFFF}) {
                        long k = TextFaces.fontKey(size, weight, style);
                        check(TextFaces.fontKeySlot(k) == f, "font key of slot " + f + " at " + size + "/" + weight);
                    }
                }
                for (int gen : new int[] {0, 1, 0x7FFFFFFF, -1}) {
                    for (int weight : new int[] {0, 400, 0xFFFF}) {
                        long k = TextFaces.typefaceKey(gen, style, weight);
                        check(TextFaces.typefaceKeySlot(k) == f, "typeface key of slot " + f + " gen " + gen);
                    }
                }
            }
        }
        // (one style's paints and typefaces never under another's key)
        check(TextFaces.fontKey(14f, 400, named(7)) != TextFaces.fontKey(14f, 400, 0), "slot 7's paint apart");
        check(TextFaces.typefaceKey(3, named(31), 400) != TextFaces.typefaceKey(3, named(15), 400), "slot 31's typeface apart");
    }

    /** Paints and typefaces of every style at a few sizes and weights, as the app's thread keeps them. */
    private static void fill(HashMap<Long, Object> paints, ConcurrentHashMap<Long, Object> typefaces, int gen) {
        int[] styles = {0, 1, 2, 4, 16, 2 | 8, 32 | 64, named(1), named(3), named(6), named(7), named(7) | 1 | 8,
            named(9), named(16), named(31) | 4};
        for (int style : styles) {
            for (int weight : new int[] {400, 700}) {
                for (float size : new float[] {12f, 34.5f}) paints.put(TextFaces.fontKey(size, weight, style), style);
                typefaces.put(TextFaces.typefaceKey(gen, style, weight), style);
            }
        }
    }

    /** 6. A face tried out changed: its own paints and typefaces let go, every other face's kept; any other: all. */
    static void forget() {
        for (int f = 0; f < 32; f++) {
            HashMap<Long, Object> paints = new HashMap<>();
            ConcurrentHashMap<Long, Object> typefaces = new ConcurrentHashMap<>();
            fill(paints, typefaces, 5);
            HashMap<Long, Object> paintsBefore = new HashMap<>(paints);
            HashMap<Long, Object> typefacesBefore = new HashMap<>(typefaces);
            TextFaces.forget(f, paints, typefaces);
            if (!TextFaces.isTry(f)) {
                check(paints.isEmpty() && typefaces.isEmpty(), "face " + f + " changed: every paint and typeface let go");
                continue;
            }
            int gone = 0;
            for (java.util.Map.Entry<Long, Object> e : paintsBefore.entrySet()) {
                boolean in = TextFaces.slotOf((Integer) e.getValue()) == f;
                if (in) gone++;
                check(paints.containsKey(e.getKey()) != in, "face " + f + " tried: paint of style 0x"
                        + Integer.toHexString((Integer) e.getValue()) + (in ? " let go" : " kept"));
                if (!in) check(paints.get(e.getKey()) == e.getValue(), "face " + f + " tried: the same paint kept");
            }
            for (java.util.Map.Entry<Long, Object> e : typefacesBefore.entrySet()) {
                boolean in = TextFaces.slotOf((Integer) e.getValue()) == f;
                check(typefaces.containsKey(e.getKey()) != in, "face " + f + " tried: typeface of style 0x"
                        + Integer.toHexString((Integer) e.getValue()) + (in ? " let go" : " kept"));
            }
            // (slots 7, 9, 16 and 31 have styles in the fill: something let go; the rest, nothing)
            boolean filled = f == 7 || f == 9 || f == 16 || f == 31;
            check((gone > 0) == filled, "face " + f + " tried: " + gone + " paints let go");
            // (the UI's and words' faces: plain, mono, serif, words, slots 1 to 6, all kept)
            check(paints.containsKey(TextFaces.fontKey(12f, 400, 0)) && paints.containsKey(TextFaces.fontKey(34.5f, 700, 2 | 8))
                    && paints.containsKey(TextFaces.fontKey(12f, 400, named(3))), "face " + f + " tried: the UI's paints kept");
            check(typefaces.containsKey(TextFaces.typefaceKey(5, 16, 400))
                    && typefaces.containsKey(TextFaces.typefaceKey(5, named(1), 700)), "face " + f + " tried: the UI's typefaces kept");
        }
    }

    /** 7. MBText's faceChanged lets go of paints and typefaces only through forget: none cleared before a face tried out. */
    static void faceChangedForgetsThroughTextFaces() throws IOException {
        String src = read("android/app/src/main/java/dev/invar/MBText.java");
        int at = src.indexOf("static void faceChanged(int f) {");
        check(at >= 0, "MBText.faceChanged found");
        if (at < 0) return;
        int end = src.indexOf("\n    }\n", at);
        String body = src.substring(at, end < 0 ? src.length() : end);
        check(body.contains("TextFaces.forget(f, paints, typefaces);"), "faceChanged lets go through TextFaces.forget");
        check(!body.contains("paints.clear()") && !body.contains("typefaces.clear()"), "faceChanged clears no paint or typeface itself");
        int tryAt = body.indexOf("if (TextFaces.isTry(f))");
        int lastPaintAt = body.indexOf("lastPaint = null;\n        lastClusters = null;");
        check(tryAt >= 0 && lastPaintAt > tryAt, "the last paint and clusters dropped outright only past a face tried out");
    }

    /**
     * 8. What a face falls back to (hostapi face_set_fallback): another slot or none; and which faces change with the
     * one they fall back to, a face tried out alone, any other as every face.
     */
    static void fallback() {
        check(TextFaces.normalizeFallback(3, 9) == 9, "3 -> 9 kept");
        check(TextFaces.normalizeFallback(3, 3) == 0, "a face falling back to itself falls back to none");
        check(TextFaces.normalizeFallback(3, 0) == 0 && TextFaces.normalizeFallback(3, -1) == 0, "0 and below: none");
        check(TextFaces.normalizeFallback(3, 32) == 0, "past the slots: none");
        check(TextFaces.normalizeFallback(3, 31) == 31, "the last slot taken");
        int[] fb = new int[TextFaces.FACES];
        check(TextFaces.fallbackDependents(9, fb) == 0L, "none falls back: nothing changes with it");
        fb[12] = 9;
        fb[20] = 9;
        long deps = TextFaces.fallbackDependents(9, fb);
        check(deps == ((1L << 12) | (1L << 20)), "faces tried out falling back: each its own bit: 0x" + Long.toHexString(deps));
        fb[3] = 9;
        deps = TextFaces.fallbackDependents(9, fb);
        check((deps & 1L) != 0, "the code face falling back to a face tried out: every face changes");
        check(TextFaces.fallbackDependents(3, fb) == 0L, "what 3 falls back to does not change with 3");
        fb[9] = 9;
        check((TextFaces.fallbackDependents(9, fb) & (1L << 9)) == 0, "a face is not its own dependent");
        check(TextFaces.fallbackDependents(0, fb) == 0L && TextFaces.fallbackDependents(32, fb) == 0L, "out of range: none");
        // (MBText's typeface: the face falling back first, then the system's)
        try {
            String src = read("android/app/src/main/java/dev/invar/MBText.java");
            int at = src.indexOf("static Typeface faceTypeface(int f, int weight, boolean italic) {");
            check(at >= 0, "MBText.faceTypeface found");
            if (at < 0) return;
            String body = src.substring(at, src.indexOf("\n    }\n", at));
            int custom = body.indexOf("addCustomFallback(faceFamily(fb, weight, italic))");
            int sys = body.indexOf("setSystemFallback(");
            check(custom >= 0 && sys > custom, "faceTypeface adds the face's fallback before the system's");
        } catch (IOException e) {
            check(false, "MBText.java read: " + e);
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

    /** 8. The same slots as hostapi says (faces_most, face_try, style_face_bits) and Apple's and Windows' hosts use. */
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

    static void fontFeatures() {
        check(TextFaces.fontFeatureSettings(false, null, false, 0).equals(""), "Android undeclared has no default");
        check(TextFaces.fontFeatureSettings(true, "", false, 0).equals(""), "declared empty is empty");
        check(
                TextFaces.fontFeatureSettings(true, "calt=1,liga=1,tnum=0,zero=1", false, 0)
                        .equals("'calt' 1, 'liga' 1, 'tnum' 0, 'zero' 1"),
                "declared features formatted");
        check(
                TextFaces.fontFeatureSettings(true, "calt=1,liga=1,clig=1,tnum=0,pwid=0,frac=0,zero=1", true, 32 | 64 | 128)
                        .equals("'calt' 0, 'liga' 0, 'clig' 0, 'tnum' 1, 'pwid' 1, 'frac' 1, 'zero' 1"),
                "noLig and style bits override declared features");
        check(
                TextFaces.fontFeatureSettings(true, "liga=1,clig=1,zero=1", false, 8)
                        .equals("'liga' 0, 'clig' 0, 'zero' 1"),
                "style & 8 overrides declared liga/clig");
    }

    public static void main(String[] args) throws IOException {
        slotBits();
        typefaceStyle();
        slotsAndTry();
        faceId();
        keySlots();
        forget();
        faceChangedForgetsThroughTextFaces();
        fallback();
        fontFeatures();
        parityWithHostapiAndHosts();
        if (failed > 0) {
            System.err.println("TextFacesTest: " + failed + " failed");
            System.exit(1);
        }
        System.out.println("TextFacesTest: ok");
    }
}
