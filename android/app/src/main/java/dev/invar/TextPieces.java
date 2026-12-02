package dev.invar;

import java.util.ArrayDeque;
import java.util.Arrays;

/**
 * Pure Java Minikin LayoutCache piece splitter and 2-way set-associative advance cache.
 * Zero Android dependencies so it runs directly under pure JDK unit tests in
 * {@code scripts/check-android-host.sh} and CI.
 */
final class TextPieces {
    /** 2-way set-associative per-font Minikin piece advance cache (lazily allocated, globally bounded). */
    static final int PIECE_SETS = 512;
    static final int PIECE_SET_MASK = PIECE_SETS - 1;
    static final int PIECE_SLOTS = PIECE_SETS * 2;
    static final int PIECE_MAX_LEN = 32;
    static final int PIECE_TABLES_MOST = 64;
    /** Minimum contiguous cached hit chars needed to split an open miss span (prevents cached spaces fragmenting cold text). */
    static final int MIN_HIT_SPLIT_CHARS = 4;

    static final int SCAN_UNITS = 1;
    static final int SCAN_MONO_ASCII = 2;
    static final int SCAN_TAB = 4;

    /**
     * Probe string verifying uniform monospaced ASCII advances (all 95 printable ASCII chars 0x20..0x7E plus common
     * kerning and programming-ligature sequences plus in-context newlines) in one getTextRunAdvances call.
     */
    static final char[] MONO_PROBE_CHARS = (
        " !\"#$%&'()*+,-./0123456789:;<=>?@ABCDEFGHIJKLMNOPQRSTUVWXYZ[\\]^_`abcdefghijklmnopqrstuvwxyz{|}~"
        + " fi fl ff ffi ffl AV To Wa Va Yo"
        + " -> <- => <= >= != == === !== :: ;; && || ++ -- --- ... /* */ // /** <=> <> ~= := >>= <<= ** //="
        + " |> <|> www ..= ..< ::= =~ !~ ?? ?. <~ ~> << >> ~~ ## /// <!-- --> <?= ?> a\nb\n"
    ).toCharArray();

    interface Measurer {
        void measure(char[] text, int start, int count, float[] outAdv, int outOffset);
    }

    /** Per-font piece advance cache embedded in {@link MBText.Clusters}. */
    static final class FontCache {
        final float[][] unitAdv = new float[256][];
        char[][] pieceKeys;
        float[][] pieceAdvs;
        int[] pieceHashes;
        byte[] pieceNextWay;
        float advScale;
        int advFaces;
        int advGen;
        byte monoAsciiState; // 0: unprobed, 1: verified uniform mono ASCII, 2: rejected
        byte shapeCalls;     // saturating counter for lazy mono probe gating (>= 6)
        float monoAdv;       // verified uniform advance in pixels for printable ASCII 0x20..0x7E
        float monoNlAdv;     // verified advance in pixels for '\n'

        void clear() {
            Arrays.fill(unitAdv, null);
            if (pieceKeys != null) {
                Arrays.fill(pieceKeys, null);
                Arrays.fill(pieceAdvs, null);
            }
            monoAsciiState = 0;
            shapeCalls = 0;
            monoAdv = 0f;
            monoNlAdv = 0f;
        }

        void dropPieceTable() {
            pieceKeys = null;
            pieceAdvs = null;
            pieceHashes = null;
            pieceNextWay = null;
        }
    }

    /** FIFO list of fonts that currently hold a multi-char piece table, bounded by {@link #pieceTablesMost}. */
    final ArrayDeque<FontCache> pieceTableFonts = new ArrayDeque<>();
    final float[] monoProbeAdv = new float[MONO_PROBE_CHARS.length];
    final int pieceTablesMost;
    int generation;

    TextPieces() {
        this(PIECE_TABLES_MOST);
    }

    TextPieces(int pieceTablesMost) {
        this.pieceTablesMost = pieceTablesMost;
    }

    /**
     * Invalidates all cached advances and releases all allocated multi-char piece tables (the glyph keys forgotten:
     * {@code MBText.keysSweep}). Never on a new GL context: advances do not depend on the atlas.
     */
    void clearAll() {
        generation++;
        while (!pieceTableFonts.isEmpty()) {
            FontCache fc = pieceTableFonts.pollFirst();
            if (fc != null) fc.dropPieceTable();
        }
    }

    /** Lets go of a font no longer used (its clusters made anew): its piece table dropped and its place in the cap freed. */
    void drop(FontCache font) {
        if (pieceTableFonts.remove(font)) font.dropPieceTable();
    }

    /** Invalidates a single font's cached 1-char and multi-char advances. */
    void invalidate(FontCache font) {
        font.clear();
        font.advGen = generation - 1;
    }

    /** Minikin's layout cache starts a new piece before each Han character. */
    static boolean isHan(char c) {
        return c >= 0x3400 && c <= 0x9FFF;
    }

    /** Minikin's layout cache breaks both before and after ASCII space and ideographic space. */
    static boolean isSpaceBreak(char c) {
        return c == ' ' || c == 0x3000;
    }

    /**
     * Characters that Android Minikin's {@code FontCollection::itemize} keeps in the preceding fallback font instead
     * of returning to the primary font: measuring them in the same {@code getTextRunAdvances} run as a preceding
     * fallback character returns the fallback font's advance (e.g. Noto Sans CJK's proportional dot) while
     * {@link MBText#draw} rasterizes standalone clusters in the primary font (e.g. JetBrains Mono's centered monospace dot).
     * AOSP's sticky allowlist also includes U+2640 (♀), U+2642 (♂), and U+2695 (⚕); those are intentionally omitted
     * here because they appear inside emoji ZWJ sequences where splitting would bisect a grapheme cluster.
     */
    static boolean isMinikinSticky(char c) {
        return c == '.' || c == ',' || c == '-' || c == ':' || c == ';' || c == '!' || c == '?'
                || c == 0x00A0 || c == 0x2010 || c == 0x2011 || c == 0x202F;
    }

    /**
     * Whether {@code c} lies outside Latin/Greek/Cyrillic/General-Punctuation (which may kern with ASCII punctuation
     * in a primary font) and may come from a fallback font that would hijack a following {@link #isMinikinSticky} char.
     */
    static boolean mayFallbackBeforeSticky(char c) {
        if (c < 0x0530) return false;
        if (c >= 0x1E00 && c <= 0x1EFF) return false;
        if (c >= 0x2000 && c <= 0x206F) return c == 0x2025 || c == 0x203B;
        return true;
    }

    /**
     * Whether {@code text[i]} is a Minikin-sticky character after a potential fallback-font base character (skipping
     * intervening combining/extending non-unit marks, e.g. {@code 中\u0301.}).
     */
    static boolean isStickyBreakAt(char[] text, int start, int i) {
        if (i <= start || !isMinikinSticky(text[i])) return false;
        int prev = i - 1;
        while (prev > start && !isUnitChar(text[prev]) && !mayFallbackBeforeSticky(text[prev])) {
            prev--;
        }
        return mayFallbackBeforeSticky(text[prev]);
    }

    /**
     * Boundaries at or coarser than AOSP Minikin's {@code LayoutUtils.cpp} piece boundaries (spaces and Han
     * ideographs) plus {@link #isStickyBreakAt}, so cached pieces match {@link #measureRunNoSticky} bit-for-bit.
     */
    static boolean isPieceBreakBefore(char c) {
        return c == ' ' || c == 0x3000 || isHan(c);
    }

    static boolean isPieceBreakAt(char[] text, int pieceStart, int i) {
        return isPieceBreakBefore(text[i]) || isStickyBreakAt(text, pieceStart, i);
    }

    /** Whether {@code c} is a standalone non-joining LTR BMP cluster unit (matching {@link #scanChars}). */
    static boolean isUnitChar(char c) {
        if (c >= 0x20 && c <= 0x7E) return true;
        if (c < 0x3000) {
            return c == '\n' || c == '\t'
                    || c == 0x00A5 || c == 0x00A7 || c == 0x00AB
                    || (c >= 0x00B0 && c <= 0x00B3) || c == 0x00B7 || c == 0x00B9
                    || (c >= 0x00BB && c <= 0x00FF)
                    || c == 0x2013 || c == 0x2014 || (c >= 0x2018 && c <= 0x201D)
                    || c == 0x2022 || c == 0x2026 || c == 0x2030
                    || c == 0x2032 || c == 0x2033 || c == 0x20AC || c == 0x2103
                    || (c >= 0x2190 && c <= 0x2193)
                    || c == 0x2212 || c == 0x221E || c == 0x2248
                    || c == 0x2260 || c == 0x2264 || c == 0x2265
                    || (c >= 0x2500 && c <= 0x257F)
                    || c == 0x2713 || c == 0x2717;
        }
        return c <= 0x3029 || (c >= 0x3041 && c <= 0x3096) || (c >= 0x30A1 && c <= 0x30FF)
                || (c >= 0x3400 && c <= 0x9FFF) || (c >= 0xAC00 && c <= 0xD7A3)
                || (c >= 0xFF01 && c <= 0xFF60);
    }

    /**
     * Single-pass scan of {@code chars[0..n)}: returns {@link #SCAN_UNITS} if every unit is an extended grapheme
     * cluster of its own (matching {@link #unitClusters}), {@link #SCAN_MONO_ASCII} if every unit is printable ASCII
     * or {@code '\n'}, and {@link #SCAN_TAB} if any tab appears.
     */
    static int scanChars(char[] chars, int n) {
        int flags = SCAN_UNITS | SCAN_MONO_ASCII;
        for (int i = 0; i < n; i++) {
            char c = chars[i];
            if (c >= 0x20 && c <= 0x7E) continue;
            if (c == '\n') continue;
            flags &= ~SCAN_MONO_ASCII;
            if (c == '\t') {
                flags |= SCAN_TAB;
                continue;
            }
            if (isHan(c)) continue;
            if (!isUnitChar(c)) flags &= ~SCAN_UNITS;
        }
        return flags;
    }

    /** Invalidates cached advances and verified mono-ASCII state if scale, faces, or global generation changed. */
    void ensureFresh(FontCache font, float scale, int faces) {
        if (font.advScale != scale || font.advFaces != faces || font.advGen != generation) {
            font.clear();
            font.advScale = scale;
            font.advFaces = faces;
            font.advGen = generation;
        }
    }

    /**
     * Verifies uniform fixed-width printable ASCII advances (and consistent newline advance) in a single
     * {@link Measurer#measure} call. Sets {@code font.monoAsciiState = 1} on exact bit-identical parity across
     * {@link #MONO_PROBE_CHARS}, or {@code 2} (rejected) otherwise.
     */
    boolean probeMonoAscii(Measurer measurer, FontCache font) {
        int m = MONO_PROBE_CHARS.length;
        measurer.measure(MONO_PROBE_CHARS, 0, m, monoProbeAdv, 0);
        float w = monoProbeAdv[0];
        if (!(w > 0f)) {
            font.monoAsciiState = 2;
            return false;
        }
        int wBits = Float.floatToRawIntBits(w);
        float nlAdv = Float.NaN;
        int nlBits = 0;
        for (int i = 0; i < m; i++) {
            float a = monoProbeAdv[i];
            if (MONO_PROBE_CHARS[i] == '\n') {
                if (Float.isNaN(nlAdv)) {
                    nlAdv = a;
                    nlBits = Float.floatToRawIntBits(a);
                } else if (Float.floatToRawIntBits(a) != nlBits) {
                    font.monoAsciiState = 2;
                    return false;
                }
            } else if (Float.floatToRawIntBits(a) != wBits) {
                font.monoAsciiState = 2;
                return false;
            }
        }
        font.monoAdv = w;
        font.monoNlAdv = Float.isNaN(nlAdv) ? 0f : nlAdv;
        font.monoAsciiState = 1;
        return true;
    }

    /**
     * Whether each of {@code chars[0..n)} is an extended grapheme cluster of its own, whatever is beside it, as ICU's
     * BreakIterator cuts them.
     */
    static boolean unitClusters(char[] chars, int n) {
        return (scanChars(chars, n) & SCAN_UNITS) != 0;
    }

    /**
     * End index of the layout piece starting at {@code i} within {@code text[0..limit)}.
     * When {@code !units}, never splits immediately before a non-unit combining/extending char (combining mark,
     * variation selector, surrogate, ZWJ, etc.), while still breaking before standalone {@link #isMinikinSticky}
     * non-unit chars ({@code U+00A0}, {@code U+2010}, {@code U+2011}) after a fallback character.
     */
    static int nextPieceEnd(char[] text, int i, int limit, boolean units) {
        int start = i;
        if (isSpaceBreak(text[i])) {
            i++;
        } else {
            i++;
            while (i < limit && !isPieceBreakAt(text, start, i)) i++;
        }
        if (!units) {
            while (i < limit && !isUnitChar(text[i]) && !isMinikinSticky(text[i])) {
                i++;
                while (i < limit && !isPieceBreakAt(text, start, i)) i++;
            }
        }
        return i;
    }

    /**
     * Measure {@code chars[start..end)} via {@code measurer}, splitting before any {@link #isStickyBreakAt}
     * boundary so Minikin resets to the primary font and advances match standalone cluster rasterization.
     */
    static void measureRunNoSticky(Measurer measurer, char[] chars, int start, int end, float[] adv) {
        int segStart = start;
        for (int i = start + 1; i < end; i++) {
            if (isStickyBreakAt(chars, segStart, i)) {
                int len = i - segStart;
                measurer.measure(chars, segStart, len, adv, segStart);
                segStart = i;
            }
        }
        int len = end - segStart;
        if (len > 0) {
            measurer.measure(chars, segStart, len, adv, segStart);
        }
    }

    static int pieceHash(char[] text, int start, int len) {
        int h = 0x811c9dc5;
        for (int i = 0; i < len; i++) {
            h = (h ^ text[start + i]) * 0x01000193;
        }
        return h;
    }

    static boolean pieceEquals(char[] a, char[] text, int start, int len) {
        if (a == null || a.length != len) return false;
        for (int i = 0; i < len; i++) {
            if (a[i] != text[start + i]) return false;
        }
        return true;
    }

    void storePiece(FontCache font, char[] text, float[] adv, int start, int end) {
        int len = end - start;
        if (len == 1) {
            char c = text[start];
            int index = c >>> 8;
            float[] page = font.unitAdv[index];
            if (page == null) {
                page = new float[256];
                Arrays.fill(page, Float.NaN);
                font.unitAdv[index] = page;
            }
            page[c & 255] = adv[start];
            return;
        }
        if (len > PIECE_MAX_LEN || pieceTablesMost <= 0) return;
        if (font.pieceKeys == null) {
            while (pieceTableFonts.size() >= pieceTablesMost) {
                FontCache victim = pieceTableFonts.pollFirst();
                if (victim != null) victim.dropPieceTable();
            }
            font.pieceKeys = new char[PIECE_SLOTS][];
            font.pieceAdvs = new float[PIECE_SLOTS][];
            font.pieceHashes = new int[PIECE_SLOTS];
            font.pieceNextWay = new byte[PIECE_SETS];
            pieceTableFonts.addLast(font);
        }
        int h = pieceHash(text, start, len);
        int set = h & PIECE_SET_MASK;
        int base = set << 1;
        int slot;
        if (font.pieceKeys[base] == null || (font.pieceHashes[base] == h && pieceEquals(font.pieceKeys[base], text, start, len))) {
            slot = base;
        } else if (font.pieceKeys[base + 1] == null || (font.pieceHashes[base + 1] == h && pieceEquals(font.pieceKeys[base + 1], text, start, len))) {
            slot = base + 1;
        } else {
            int way = font.pieceNextWay[set] & 1;
            font.pieceNextWay[set] = (byte) (way ^ 1);
            slot = base + way;
        }
        char[] key = font.pieceKeys[slot];
        float[] val = font.pieceAdvs[slot];
        if (key == null || key.length != len) {
            key = new char[len];
            val = new float[len];
            font.pieceKeys[slot] = key;
            font.pieceAdvs[slot] = val;
        }
        System.arraycopy(text, start, key, 0, len);
        System.arraycopy(adv, start, val, 0, len);
        font.pieceHashes[slot] = h;
    }

    /**
     * Reuse exact advances of Minikin layout pieces (1-char Han/space/word pieces in {@code unitAdv} and multi-char
     * pieces up to {@link #PIECE_MAX_LEN} chars in a 2-way set-associative table). Consecutive misses separated only
     * by short hit runs ({@code < MIN_HIT_SPLIT_CHARS}, e.g. cached spaces between brand-new words) are coalesced into
     * one {@link Measurer#measure} call so cold text on a warm font never fragments into per-word JNI calls.
     */
    void measurePieces(Measurer measurer, FontCache font, char[] text, int n, float[] adv,
            float scale, int faces, boolean units) {
        if (n <= 0) return;
        ensureFresh(font, scale, faces);
        int missStart = -1;
        int hitRunStart = -1;
        int i = 0;
        while (i < n) {
            int pStart = i;
            i = nextPieceEnd(text, pStart, n, units);
            int len = i - pStart;
            boolean hit = false;
            if (len == 1) {
                char c = text[pStart];
                if (units || isUnitChar(c)) {
                    float[] page = font.unitAdv[c >>> 8];
                    if (page != null) {
                        float w = page[c & 255];
                        if (!Float.isNaN(w)) {
                            adv[pStart] = w;
                            hit = true;
                        }
                    }
                }
            } else if (len <= PIECE_MAX_LEN && font.pieceKeys != null) {
                int h = pieceHash(text, pStart, len);
                int base = (h & PIECE_SET_MASK) << 1;
                if (font.pieceHashes[base] == h && pieceEquals(font.pieceKeys[base], text, pStart, len)) {
                    System.arraycopy(font.pieceAdvs[base], 0, adv, pStart, len);
                    hit = true;
                } else if (font.pieceHashes[base + 1] == h && pieceEquals(font.pieceKeys[base + 1], text, pStart, len)) {
                    System.arraycopy(font.pieceAdvs[base + 1], 0, adv, pStart, len);
                    hit = true;
                }
            }
            if (hit) {
                if (missStart >= 0) {
                    if (hitRunStart < 0) hitRunStart = pStart;
                    if (i - hitRunStart >= MIN_HIT_SPLIT_CHARS) {
                        flushMissSpan(measurer, font, text, adv, missStart, hitRunStart, units);
                        missStart = -1;
                        hitRunStart = -1;
                    }
                }
            } else {
                if (missStart < 0) missStart = pStart;
                hitRunStart = -1;
            }
        }
        if (missStart >= 0) {
            flushMissSpan(measurer, font, text, adv, missStart, hitRunStart >= 0 ? hitRunStart : n, units);
        }
    }

    void flushMissSpan(Measurer measurer, FontCache font, char[] text, float[] adv,
            int start, int end, boolean units) {
        int count = end - start;
        if (count == 0) return;
        measureRunNoSticky(measurer, text, start, end, adv);
        int i = start;
        while (i < end) {
            int pStart = i;
            i = nextPieceEnd(text, pStart, end, units);
            if (units) {
                storePiece(font, text, adv, pStart, i);
            } else {
                boolean allSafe = true;
                for (int k = pStart; k < i; k++) {
                    if (!isUnitChar(text[k])) {
                        allSafe = false;
                        break;
                    }
                }
                if (allSafe) storePiece(font, text, adv, pStart, i);
            }
        }
    }
}
