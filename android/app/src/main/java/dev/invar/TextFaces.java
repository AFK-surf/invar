package dev.invar;

import java.util.ArrayList;
import java.util.List;
import java.util.Map;

/**
 * The face slots a style names and which face a style is set in (hostapi style.mbt: {@code faces_most},
 * {@code face_try}, {@code style_face_bits}), as {@code apple_text.m} and {@code win_text.cpp} have them. Zero
 * Android dependencies so it runs under the pure-JDK unit tests in {@code scripts/check-android-host.sh}.
 */
final class TextFaces {
    private TextFaces() {}

    /** Face slots 1 to 31 (0: none named), five style bits from bit 8 (hostapi faces_most, style_face_bits). */
    static final int FACES = 32;
    /**
     * The first slot whose change is its own (hostapi face_try, the faces tried out: 7 to 31): only what was measured
     * and drawn in it is forgotten (its slot's generation moves on), not every face's (the faces' generation).
     */
    static final int FACE_TRY = 7;
    /** The style bits naming a face (hostapi style_face_bits). */
    static final int FACE_BITS = (FACES - 1) << 8;

    /**
     * The style bits a typeface is chosen by ({@link #faceId}, the system face, the slant): the face named
     * ({@link #FACE_BITS}), code's (2), the serif one (4), what people wrote (16), italic (1). Not letter spacing (8),
     * tabular digits (32), narrow marks (64) or diagonal fractions (128), which are the paint's font features, nor the
     * size, the paint's too: fonts of every size and feature share one.
     */
    static final int TYPEFACE_STYLE = FACE_BITS | 0x17;

    /** Which face slots have fonts given. */
    interface Given {
        boolean given(int f);
    }

    /** The face slot a style names (0: none). */
    static int slotOf(int style) {
        return (style >>> 8) & (FACES - 1);
    }

    /** A slot faces may be given to (1 to 31). */
    static boolean isSlot(int f) {
        return f > 0 && f < FACES;
    }

    /** A slot whose change forgets only what was measured and drawn in it ({@link #FACE_TRY} to 31). */
    static boolean isTry(int f) {
        return f >= FACE_TRY && f < FACES;
    }

    /**
     * The face a style is set in: the one it names (0 where that has none given); else code's (3) for the code face;
     * none (the system's serif) for the serif face, before what people wrote (2); else the app's words' (1); 0 none.
     */
    static int faceId(int style, Given g) {
        int f = slotOf(style);
        if (f > 0) return g.given(f) ? f : 0;
        if ((style & 2) != 0) return g.given(3) ? 3 : 0;
        if ((style & 4) != 0) return 0;
        if ((style & 16) != 0 && g.given(2)) return 2;
        return g.given(1) ? 1 : 0;
    }

    /**
     * What face {@code face} falls back to as it is asked to fall back to {@code fallback} (hostapi face_set_fallback):
     * another slot, or 0 for none (the face itself, or one out of range).
     */
    static int normalizeFallback(int face, int fallback) {
        return isSlot(fallback) && fallback != face ? fallback : 0;
    }

    /**
     * The faces falling back to face {@code f} ({@code fallback[s] == f}), which change with it: bit 0 set where one
     * is not a face tried out (everything forgotten, as for a change of every face), bit {@code s} for each face tried
     * out {@code s}; 0 where none does.
     */
    static long fallbackDependents(int f, int[] fallback) {
        if (!isSlot(f)) return 0L;
        long deps = 0L;
        for (int s = 1; s < FACES; s++) {
            if (s == f || fallback[s] != f) continue;
            deps |= isTry(s) ? 1L << s : 1L;
        }
        return deps;
    }

    /** A font's key (a paint's): its size's bits, its weight and its style. */
    static long fontKey(float size, int weight, int style) {
        return ((long) Float.floatToIntBits(size) << 32) | ((long) (weight & 0xFFFF) << 16) | (style & 0xFFFF);
    }

    /** A typeface's key: the faces' generation, the style bits it is chosen by ({@link #TYPEFACE_STYLE}) and its weight. */
    static long typefaceKey(int facesGen, int style, int weight) {
        return ((long) facesGen << 32) | ((long) (style & TYPEFACE_STYLE) << 16) | (weight & 0xFFFF);
    }

    /** The face slot a font key's style names. */
    static int fontKeySlot(long fontKey) {
        return slotOf((int) (fontKey & 0xFFFF));
    }

    /** The face slot a typeface key's style names. */
    static int typefaceKeySlot(long typefaceKey) {
        return slotOf((int) ((typefaceKey >>> 16) & 0xFFFF));
    }

    /**
     * What was made in the faces before face {@code f} changed let go of: paints (by {@link #fontKey}) and typefaces
     * (by {@link #typefaceKey}). A face tried out ({@link #isTry}): only those of styles naming its slot, the only
     * styles set in it ({@link #faceId}), every other face's kept; any other: all of them (the faces' generation moves
     * on, and a face of 1 to 6 is also every unnamed style's fallback).
     */
    static void forget(int f, Map<Long, ?> paints, Map<Long, ?> typefaces) {
        if (!isTry(f)) {
            paints.clear();
            typefaces.clear();
            return;
        }
        paints.keySet().removeIf(k -> fontKeySlot(k) == f);
        typefaces.keySet().removeIf(k -> typefaceKeySlot(k) == f);
    }

    private static void upsertFeature(List<String> tags, List<Integer> vals, String tag, int val) {
        for (int i = 0; i < tags.size(); i++) {
            if (tags.get(i).equals(tag)) {
                vals.set(i, val);
                return;
            }
        }
        tags.add(tag);
        vals.add(val);
    }

    private static void parseFeaturesCsv(List<String> tags, List<Integer> vals, String spec) {
        if (spec == null || spec.isEmpty()) return;
        for (String part : spec.split(",")) {
            int eq = part.indexOf('=');
            if (eq != 4 || eq + 1 >= part.length()) continue;
            try {
                upsertFeature(tags, vals, part.substring(0, 4), Integer.parseInt(part.substring(5)));
            } catch (NumberFormatException ignored) {}
        }
    }

    /**
     * Build the Android {@code Paint.setFontFeatureSettings} string with priority (low -&gt; high):
     * declared slot features (no host default on Android) -&gt; per-face {@code noLig} -&gt; run-level style bits
     * ({@code 8}: liga/clig off, {@code 32}: tnum, {@code 64}: pwid, {@code 128}: frac).
     */
    static String fontFeatureSettings(boolean featSet, String featSpec, boolean noLig, int style) {
        List<String> tags = new ArrayList<>();
        List<Integer> vals = new ArrayList<>();
        if (featSet) parseFeaturesCsv(tags, vals, featSpec);
        if (noLig) {
            upsertFeature(tags, vals, "calt", 0);
            upsertFeature(tags, vals, "liga", 0);
            upsertFeature(tags, vals, "clig", 0);
        } else if ((style & 8) != 0) {
            upsertFeature(tags, vals, "liga", 0);
            upsertFeature(tags, vals, "clig", 0);
        }
        if ((style & 32) != 0) upsertFeature(tags, vals, "tnum", 1);
        if ((style & 64) != 0) upsertFeature(tags, vals, "pwid", 1);
        if ((style & 128) != 0) upsertFeature(tags, vals, "frac", 1);
        if (tags.isEmpty()) return "";
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < tags.size(); i++) {
            if (i > 0) sb.append(", ");
            sb.append('\'').append(tags.get(i)).append("' ").append(vals.get(i));
        }
        return sb.toString();
    }
}
