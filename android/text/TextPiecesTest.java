package dev.invar;

import java.util.ArrayList;
import java.util.List;

/**
 * Pure-JDK deterministic unit tests for {@link TextPieces}.
 * Run via {@code scripts/check-android-host.sh}.
 */
public final class TextPiecesTest {
    private static int failed;

    private static void check(boolean ok, String what) {
        if (ok) return;
        failed++;
        StackTraceElement at = new Throwable().getStackTrace()[1];
        System.err.println("TextPiecesTest.java:" + at.getLineNumber() + ": failed: " + what);
    }

    static final class RecordingMeasurer implements TextPieces.Measurer {
        final List<String> calls = new ArrayList<>();

        @Override
        public void measure(char[] text, int start, int count, float[] outAdv, int outOffset) {
            calls.add(new String(text, start, count));
            for (int i = 0; i < count; i++) {
                char c = text[start + i];
                outAdv[outOffset + i] = (c & 0xFF) + 0.5f;
            }
        }
    }

    private static List<String> splitPieces(String s) {
        char[] cs = s.toCharArray();
        boolean units = TextPieces.unitClusters(cs, cs.length);
        List<String> out = new ArrayList<>();
        int i = 0;
        while (i < cs.length) {
            int end = TextPieces.nextPieceEnd(cs, i, cs.length, units);
            out.add(s.substring(i, end));
            i = end;
        }
        return out;
    }

    /** 1. Piece boundary splitting: Han, ASCII/ideographic spaces, and !units non-standalone chars. */
    static void pieceBoundaries() {
        List<String> latin = splitPieces("alpha beta\u3000gamma");
        check(latin.equals(List.of("alpha", " ", "beta", "\u3000", "gamma")),
                "latin+spaces split: " + latin);

        // Han breaks before each Han char, attaching trailing non-Han punctuation/latin to the Han piece.
        // U+4E2D (Han) U+6587 (Han) "abc" -> ["\u4E2D", "\u6587abc"]
        List<String> cjk = splitPieces("\u4E2D\u6587abc \u6F22\u5B57");
        check(cjk.equals(List.of("\u4E2D", "\u6587abc", " ", "\u6F22", "\u5B57")),
                "han+latin split: " + cjk);

        // Non-unit combining mark U+0301 attaches to preceding char and must not split before it.
        List<String> comb = splitPieces("a\u0301 \u4E2D\u0301b");
        check(comb.equals(List.of("a\u0301", " ", "\u4E2D\u0301b")),
                "combining mark stays attached: " + comb);

        // Leading space followed by combining mark in !units run stays merged.
        List<String> spaceComb = splitPieces(" \u0301x y");
        check(spaceComb.equals(List.of(" \u0301x", " ", "y")),
                "space+combining mark merged: " + spaceComb);

        // Surrogate pair (emoji) in !units run never splits before the non-unit surrogate, keeping it attached
        // to the preceding space inside the unsafe piece while surrounding safe pieces ("hi", "ok") stay separate.
        String emojiStr = "hi \uD83D\uDE00 ok";
        List<String> emoji = splitPieces(emojiStr);
        check(emoji.equals(List.of("hi", " \uD83D\uDE00", " ", "ok")),
                "surrogate pair intact: " + emoji);
    }

    /** 2. 1-char unitAdv and 2..32-char 2-way table hits proven via value poisoning. */
    static void cacheHitsAndValuePoisoning() {
        TextPieces tp = new TextPieces();
        TextPieces.FontCache font = new TextPieces.FontCache();
        RecordingMeasurer m = new RecordingMeasurer();

        String s = "\u4E2D alpha beta";
        char[] cs = s.toCharArray();
        float[] adv = new float[cs.length];
        tp.measurePieces(m, font, cs, cs.length, adv, 2f, 1, true);
        check(m.calls.size() == 1 && m.calls.get(0).equals(s), "cold call coalesced whole string");
        check(font.pieceKeys != null, "multi-char piece table allocated");

        // Poison 1-char unitAdv for Han char U+4E2D and multi-char piece "alpha".
        char han = '\u4E2D';
        float[] hanPage = font.unitAdv[han >>> 8];
        check(hanPage != null && !Float.isNaN(hanPage[han & 255]), "1-char Han cached in unitAdv");
        hanPage[han & 255] = 333.25f;

        char[] alpha = "alpha".toCharArray();
        int ah = TextPieces.pieceHash(alpha, 0, alpha.length);
        int abase = (ah & TextPieces.PIECE_SET_MASK) << 1;
        int aslot = TextPieces.pieceEquals(font.pieceKeys[abase], alpha, 0, alpha.length) ? abase : abase + 1;
        check(TextPieces.pieceEquals(font.pieceKeys[aslot], alpha, 0, alpha.length), "alpha stored in 2-way table");
        font.pieceAdvs[aslot][0] = 777.5f;

        // Warm lookup must NOT call measurer and must return the poisoned values.
        m.calls.clear();
        tp.measurePieces(m, font, cs, cs.length, adv, 2f, 1, true);
        check(m.calls.isEmpty(), "warm lookup made zero measurer calls: " + m.calls);
        check(Float.floatToRawIntBits(adv[0]) == Float.floatToRawIntBits(333.25f),
                "1-char unitAdv hit returned poisoned value: " + adv[0]);
        check(Float.floatToRawIntBits(adv[2]) == Float.floatToRawIntBits(777.5f),
                "multi-char piece cache hit returned poisoned value: " + adv[2]);
    }

    /** 3. Coalescing consecutive misses & short hit runs (< MIN_HIT_SPLIT_CHARS = 4) vs splitting >= 4-char hits. */
    static void coalescingShortHitsAndSplittingLongHits() {
        TextPieces tp = new TextPieces();
        TextPieces.FontCache font = new TextPieces.FontCache();
        RecordingMeasurer m = new RecordingMeasurer();

        // Warm only space ' ' and 4-char word "warm".
        char[] seed = " warm".toCharArray();
        tp.measurePieces(m, font, seed, seed.length, new float[seed.length], 1f, 0, true);
        m.calls.clear();

        // Cold words separated only by cached 1-char spaces (< 4 chars) must coalesce into a SINGLE measurer call!
        String cold = "one two three";
        char[] coldChars = cold.toCharArray();
        tp.measurePieces(m, font, coldChars, coldChars.length, new float[coldChars.length], 1f, 0, true);
        check(m.calls.size() == 1 && m.calls.get(0).equals(cold),
                "cached spaces inside cold text coalesced into 1 call: " + m.calls);

        // Cold words separated by a cached 4-char hit ("warm", >= MIN_HIT_SPLIT_CHARS) must split into 2 calls!
        m.calls.clear();
        String split = "left warm right";
        char[] splitChars = split.toCharArray();
        tp.measurePieces(m, font, splitChars, splitChars.length, new float[splitChars.length], 1f, 0, true);
        check(m.calls.size() == 2 && m.calls.get(0).equals("left") && m.calls.get(1).equals("right"),
                "4-char cached hit split miss spans cleanly: " + m.calls);
    }

    /** 4. Global PIECE_TABLES_MOST FIFO eviction cap. */
    static void globalPieceTableCapFifoEviction() {
        TextPieces tp = new TextPieces();
        RecordingMeasurer m = new RecordingMeasurer();
        char[] word = "hello world".toCharArray();
        float[] adv = new float[word.length];

        List<TextPieces.FontCache> fonts = new ArrayList<>();
        int total = TextPieces.PIECE_TABLES_MOST + 5;
        for (int i = 0; i < total; i++) {
            TextPieces.FontCache fc = new TextPieces.FontCache();
            fonts.add(fc);
            tp.measurePieces(m, fc, word, word.length, adv, 1f, 0, true);
        }
        check(tp.pieceTableFonts.size() == TextPieces.PIECE_TABLES_MOST,
                "pieceTableFonts capped at " + TextPieces.PIECE_TABLES_MOST + ", got " + tp.pieceTableFonts.size());
        for (int i = 0; i < 5; i++) {
            check(fonts.get(i).pieceKeys == null, "oldest font " + i + " piece table evicted");
        }
        for (int i = 5; i < total; i++) {
            check(fonts.get(i).pieceKeys != null, "newer font " + i + " piece table retained");
        }
    }

    /** 5. Invalidation via scale, faces, invalidate(font), reset(), and clearAll(). */
    static void invalidationPaths() {
        TextPieces tp = new TextPieces();
        TextPieces.FontCache f1 = new TextPieces.FontCache();
        TextPieces.FontCache f2 = new TextPieces.FontCache();
        RecordingMeasurer m = new RecordingMeasurer();
        char[] cs = "\u4E2D alpha".toCharArray();
        float[] adv = new float[cs.length];

        tp.measurePieces(m, f1, cs, cs.length, adv, 1f, 1, true);
        tp.measurePieces(m, f2, cs, cs.length, adv, 1f, 1, true);
        m.calls.clear();

        // Single-font invalidate clears f1 without touching f2.
        tp.invalidate(f1);
        tp.measurePieces(m, f2, cs, cs.length, adv, 1f, 1, true);
        check(m.calls.isEmpty(), "invalidate(f1) kept f2 warm");
        tp.measurePieces(m, f1, cs, cs.length, adv, 1f, 1, true);
        check(m.calls.size() == 1, "invalidate(f1) forced f1 re-measure");

        // Scale change invalidates f1.
        m.calls.clear();
        tp.measurePieces(m, f1, cs, cs.length, adv, 2f, 1, true);
        check(m.calls.size() == 1, "scale change forced re-measure");

        // Faces change invalidates f1.
        m.calls.clear();
        tp.measurePieces(m, f1, cs, cs.length, adv, 2f, 2, true);
        check(m.calls.size() == 1, "faces change forced re-measure");

        // clearAll() drops tables and invalidates unitAdv for all fonts.
        m.calls.clear();
        tp.clearAll();
        check(tp.pieceTableFonts.isEmpty() && f1.pieceKeys == null && f2.pieceKeys == null,
                "clearAll dropped all piece tables");
        tp.measurePieces(m, f1, cs, cs.length, adv, 2f, 2, true);
        check(m.calls.size() == 1, "clearAll invalidated unitAdv and forced re-measure");

        // reset() drops tables and invalidates unitAdv for all fonts.
        m.calls.clear();
        tp.reset();
        check(tp.pieceTableFonts.isEmpty() && f1.pieceKeys == null, "reset dropped piece tables");
        tp.measurePieces(m, f1, cs, cs.length, adv, 2f, 2, true);
        check(m.calls.size() == 1, "reset invalidated unitAdv and forced re-measure");
    }

    /** 6. Boundaries: empty string, 1-char, 32-char upper bound, 33+ char direct fallback, and unsafe !units skip. */
    static void lengthAndUnsafeBoundaries() {
        TextPieces tp = new TextPieces();
        TextPieces.FontCache font = new TextPieces.FontCache();
        RecordingMeasurer m = new RecordingMeasurer();

        // Empty string: no-op, zero calls.
        tp.measurePieces(m, font, new char[0], 0, new float[0], 1f, 0, true);
        check(m.calls.isEmpty() && font.pieceKeys == null, "empty string makes 0 calls");

        // Single char: uses unitAdv only, does not allocate multi-char piece table.
        char[] single = {'x'};
        float[] adv1 = new float[1];
        tp.measurePieces(m, font, single, 1, adv1, 1f, 0, true);
        check(m.calls.size() == 1 && font.pieceKeys == null, "1-char does not allocate multi-char table");
        m.calls.clear();
        tp.measurePieces(m, font, single, 1, adv1, 1f, 0, true);
        check(m.calls.isEmpty(), "1-char hits unitAdv on second call");

        // 32-char piece (exact PIECE_MAX_LEN): cached and hits on second call.
        String len32 = "a".repeat(TextPieces.PIECE_MAX_LEN);
        char[] c32 = len32.toCharArray();
        float[] adv32 = new float[c32.length];
        m.calls.clear();
        tp.measurePieces(m, font, c32, c32.length, adv32, 1f, 0, true);
        check(m.calls.size() == 1 && font.pieceKeys != null, "32-char piece stored");
        m.calls.clear();
        tp.measurePieces(m, font, c32, c32.length, adv32, 1f, 0, true);
        check(m.calls.isEmpty(), "32-char piece hits cache");

        // 33-char piece (> PIECE_MAX_LEN): never cached, always calls measurer directly.
        String len33 = "b".repeat(TextPieces.PIECE_MAX_LEN + 1);
        char[] c33 = len33.toCharArray();
        float[] adv33 = new float[c33.length];
        m.calls.clear();
        tp.measurePieces(m, font, c33, c33.length, adv33, 1f, 0, true);
        tp.measurePieces(m, font, c33, c33.length, adv33, 1f, 0, true);
        check(m.calls.size() == 2, "33-char piece bypasses cache and calls measurer every time: " + m.calls.size());

        // Unsafe !units piece (combining mark) is never cached, while safe neighbor piece IS cached.
        String mixed = "safe a\u0301";
        char[] cm = mixed.toCharArray();
        float[] advm = new float[cm.length];
        m.calls.clear();
        tp.measurePieces(m, font, cm, cm.length, advm, 1f, 0, false);
        check(m.calls.size() == 1, "initial mixed !units measured in 1 call");
        m.calls.clear();
        tp.measurePieces(m, font, cm, cm.length, advm, 1f, 0, false);
        check(m.calls.size() == 1 && m.calls.get(0).equals("a\u0301"),
                "safe piece hit cache while unsafe combining piece re-measured: " + m.calls);
    }

    /** 7. SCAN_MONO_ASCII classification, verified mono-ASCII probing, rejection, and invalidation. */
    static void monoAsciiScanAndProbe() {
        char[] code = "if (a != b) {\n  return x + 1;\n}\n".toCharArray();
        int fCode = TextPieces.scanChars(code, code.length);
        check((fCode & TextPieces.SCAN_UNITS) != 0 && (fCode & TextPieces.SCAN_MONO_ASCII) != 0
                && (fCode & TextPieces.SCAN_TAB) == 0, "ASCII + newline sets SCAN_UNITS | SCAN_MONO_ASCII");

        char[] withTab = "a\tb".toCharArray();
        int fTab = TextPieces.scanChars(withTab, withTab.length);
        check((fTab & TextPieces.SCAN_UNITS) != 0 && (fTab & TextPieces.SCAN_MONO_ASCII) == 0
                && (fTab & TextPieces.SCAN_TAB) != 0, "tab clears SCAN_MONO_ASCII and sets SCAN_TAB");

        char[] withHan = "ok \u4E2D".toCharArray();
        int fHan = TextPieces.scanChars(withHan, withHan.length);
        check((fHan & TextPieces.SCAN_UNITS) != 0 && (fHan & TextPieces.SCAN_MONO_ASCII) == 0,
                "Han clears SCAN_MONO_ASCII while keeping SCAN_UNITS");

        TextPieces tp = new TextPieces();
        TextPieces.FontCache monoFont = new TextPieces.FontCache();
        tp.ensureFresh(monoFont, 2.5f, 1);
        TextPieces.Measurer uniformMono = (text, start, count, outAdv, outOffset) -> {
            for (int i = 0; i < count; i++) {
                outAdv[outOffset + i] = text[start + i] == '\n' ? 0f : 18.75f;
            }
        };
        check(tp.probeMonoAscii(uniformMono, monoFont), "uniform mono measurer passes probeMonoAscii");
        check(monoFont.monoAsciiState == 1 && Float.floatToRawIntBits(monoFont.monoAdv) == Float.floatToRawIntBits(18.75f)
                && Float.floatToRawIntBits(monoFont.monoNlAdv) == Float.floatToRawIntBits(0f),
                "verified mono advances recorded bit-exactly");

        // Scale change invalidates monoAsciiState and resets shapeCalls.
        monoFont.shapeCalls = 6;
        tp.ensureFresh(monoFont, 3.0f, 1);
        check(monoFont.monoAsciiState == 0 && monoFont.shapeCalls == 0, "scale change resets monoAsciiState");

        // Faces change invalidates monoAsciiState.
        check(tp.probeMonoAscii(uniformMono, monoFont), "re-probe after scale change passes");
        tp.ensureFresh(monoFont, 3.0f, 2);
        check(monoFont.monoAsciiState == 0, "faces change resets monoAsciiState");

        // clearAll() bumps generation and invalidates monoAsciiState on next ensureFresh.
        check(tp.probeMonoAscii(uniformMono, monoFont), "re-probe before clearAll passes");
        tp.clearAll();
        tp.ensureFresh(monoFont, 3.0f, 2);
        check(monoFont.monoAsciiState == 0, "clearAll resets monoAsciiState");

        // Proportional measurer is rejected with monoAsciiState == 2.
        TextPieces.FontCache propFont = new TextPieces.FontCache();
        tp.ensureFresh(propFont, 2.5f, 1);
        TextPieces.Measurer proportional = (text, start, count, outAdv, outOffset) -> {
            for (int i = 0; i < count; i++) {
                outAdv[outOffset + i] = text[start + i] == 'i' ? 6f : 14f;
            }
        };
        check(!tp.probeMonoAscii(proportional, propFont) && propFont.monoAsciiState == 2,
                "proportional measurer rejected with monoAsciiState == 2");

        // Context-dependent newline advance mismatch is rejected with monoAsciiState == 2.
        TextPieces.FontCache badNlFont = new TextPieces.FontCache();
        tp.ensureFresh(badNlFont, 2.5f, 1);
        TextPieces.Measurer badNl = (text, start, count, outAdv, outOffset) -> {
            int seenNl = 0;
            for (int i = 0; i < count; i++) {
                if (text[start + i] == '\n') {
                    outAdv[outOffset + i] = (seenNl++ == 0) ? 0f : 4f;
                } else {
                    outAdv[outOffset + i] = 16f;
                }
            }
        };
        check(!tp.probeMonoAscii(badNl, badNlFont) && badNlFont.monoAsciiState == 2,
                "inconsistent newline advance rejected with monoAsciiState == 2");
    }

    /**
     * 8. Minikin sticky punctuation after fallback scripts (e.g. "着打球.md" in monospace):
     * breaks measurement runs & cached pieces before sticky punctuation after CJK/fallback chars (including
     * intervening combining marks and non-unit sticky spaces/hyphens), while preserving Latin/Greek/Cyrillic
     * kerning, multi-char ASCII operators, and emoji ZWJ sequences.
     */
    static void stickyPunctAfterFallback() {
        // Simulated Minikin measurer: returns 24f for primary monospace ASCII/sticky chars, 40f for fallback chars,
        // and simulates Minikin's sticky-font bug by returning 12f whenever a sticky char is measured in the same
        // run immediately following a fallback char (or combining mark after a fallback char).
        TextPieces.Measurer stickySim = (text, start, count, outAdv, outOffset) -> {
            boolean inFallback = false;
            for (int i = 0; i < count; i++) {
                char c = text[start + i];
                if (TextPieces.mayFallbackBeforeSticky(c)) {
                    inFallback = true;
                    outAdv[outOffset + i] = 40f;
                } else if (TextPieces.isMinikinSticky(c) && inFallback) {
                    outAdv[outOffset + i] = 12f; // buggy proportional fallback advance if not split!
                } else if (!TextPieces.isUnitChar(c) && !TextPieces.isMinikinSticky(c)) {
                    outAdv[outOffset + i] = 0f; // combining mark preserves inFallback state
                } else {
                    inFallback = false;
                    outAdv[outOffset + i] = 24f;
                }
            }
        };

        String[] cases = {
            "着打球.md", "球,md", "球-md", "球!md", "球:md", "球;md", "球?md",
            "球...a", "球->a", "球!=a", "球::a",
            "あ.md", "ア.md", "한.md", "。!m", "，.m", "中\u0301.md",
            "球\u00A0m", "球\u2010m", "球\u2011m", "球\u202Fm", "※.md", "℃.md", "مرحبا.العربية", "ع.md"
        };
        for (String s : cases) {
            char[] cs = s.toCharArray();
            boolean units = TextPieces.unitClusters(cs, cs.length);
            TextPieces tp = new TextPieces();
            TextPieces.FontCache font = new TextPieces.FontCache();
            float[] cold = new float[cs.length];
            tp.measurePieces(stickySim, font, cs, cs.length, cold, 2.5f, 1, units);

            boolean found = false;
            for (int i = 1; i < cs.length; i++) {
                if (!TextPieces.isStickyBreakAt(cs, 0, i)) continue;
                found = true;
                check(Float.floatToRawIntBits(cold[i]) == Float.floatToRawIntBits(24f),
                        "cold sticky char '" + cs[i] + "' in \"" + s + "\" got=" + cold[i] + " want=24.0");
                // Warm piece cache must produce bit-identical advances.
                float[] warm = new float[cs.length];
                tp.measurePieces(stickySim, font, cs, cs.length, warm, 2.5f, 1, units);
                check(Float.floatToRawIntBits(warm[i]) == Float.floatToRawIntBits(24f),
                        "warm sticky char '" + cs[i] + "' in \"" + s + "\" got=" + warm[i] + " want=24.0");
                // Direct Bidi run path (measureRunNoSticky) must also split and match bit-for-bit.
                float[] runAdv = new float[cs.length];
                TextPieces.measureRunNoSticky(stickySim, cs, 0, cs.length, runAdv);
                check(Float.floatToRawIntBits(runAdv[i]) == Float.floatToRawIntBits(24f),
                        "measureRunNoSticky char '" + cs[i] + "' in \"" + s + "\" got=" + runAdv[i] + " want=24.0");
                break;
            }
            check(found, "expected sticky break in \"" + s + "\"");
        }

        // Verify exact piece split of "着打球.md" -> ["着", "打", "球", ".md"]
        check(splitPieces("着打球.md").equals(List.of("着", "打", "球", ".md")),
                "着打球.md pieces: " + splitPieces("着打球.md"));
        // Combining mark after fallback still breaks before '.' -> ["中\u0301", ".md"]
        check(splitPieces("中\u0301.md").equals(List.of("中\u0301", ".md")),
                "combining+sticky pieces: " + splitPieces("中\u0301.md"));

        // Latin / Greek / Cyrillic / General-Punctuation kerning & operators must NOT split.
        String[] noSplit = {
            "T.V.", "Ä?é.", "Ω.α", "Я,a", "a->b", "a!=b", "a::b", "a...b", "—.", "“.”",
            "\uD83D\uDC69\u200D\u2695\uFE0F" // emoji ZWJ with U+2695 must stay intact
        };
        for (String s : noSplit) {
            char[] cs = s.toCharArray();
            for (int i = 1; i < cs.length; i++) {
                check(!TextPieces.isStickyBreakAt(cs, 0, i),
                        "unexpected sticky break at " + i + " in \"" + s + "\"");
            }
            check(splitPieces(s).size() == 1, "expected single unsplit piece for \"" + s + "\": " + splitPieces(s));
        }
    }

    public static void main(String[] args) {
        pieceBoundaries();
        cacheHitsAndValuePoisoning();
        coalescingShortHitsAndSplittingLongHits();
        globalPieceTableCapFifoEviction();
        invalidationPaths();
        lengthAndUnsafeBoundaries();
        monoAsciiScanAndProbe();
        stickyPunctAfterFallback();
        if (failed > 0) {
            System.err.println("TextPiecesTest: " + failed + " failed");
            System.exit(1);
        }
        System.out.println("TextPiecesTest: ok");
    }
}
