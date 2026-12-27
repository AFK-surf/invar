package dev.invar;

import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.PorterDuff;
import android.graphics.PorterDuffXfermode;
import android.graphics.Rect;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.icu.text.Bidi;
import android.icu.text.BreakIterator;
import android.opengl.GLES30;
import android.os.Build;
import android.text.Layout;
import android.text.StaticLayout;
import android.text.TextPaint;

import java.io.File;
import java.io.FileOutputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.concurrent.ConcurrentHashMap;

/**
 * Text with Android's own engine: grapheme clusters and their advances
 * (with kerning, from Paint.getTextRunAdvances), and each cluster rasterized
 * as it is asked for, put where the app says (hostapi's atlas.pion: what goes where,
 * and what makes room) in an atlas: the words' (their cover, a byte a texel)
 * or colour glyphs' (RGBA). Called on the app's thread
 * only (MBView's), but for the drawing ahead (ahead): the glyphs shaped and not drawn
 * yet, drawn on a dedicated thread and taken when they are first asked
 * for; what was put in a frame handed over with it (MBView.handOver) and
 * uploaded on the GL thread once, a row of the atlas at a time, before the
 * frame is drawn (upload; flush with both on one thread).
 */
final class MBText {
    static final class Entry extends GlyphsAhead.Slot<Drawn> {
        final String text;
        final float size;
        final int weight;
        final int style;  // 1 italic, 2 the code face
        final boolean mayColour;
        // All phases at a scale and face generation share the same ink bounds.
        volatile GlyphBounds bounds;

        Entry(String text, float size, int weight, int style) {
            this.text = text;
            this.size = size;
            this.weight = weight;
            this.style = style;
            this.mayColour = mayBeColour(text);
        }
    }

    /** The phase-independent bounds. The rectangle is read-only after publication. */
    static final class GlyphBounds {
        final Rect rect = new Rect();
        final float scale;
        final int faces;
        final int slotGen;

        GlyphBounds(Entry e, float scale, int faces, int slotGen, Paint p) {
            this.scale = scale;
            this.faces = faces;
            this.slotGen = slotGen;
            p.getTextBounds(e.text, 0, e.text.length(), rect);
        }
    }

    /**
     * A cluster drawn in white, a pixel round its bounds (none: nothing to draw), at a scale, in the faces as they were,
     * moved right by its phase: where its picture's top left is from the pen (pixels).
     */
    static final class Drawn {
        Bitmap bmp;
        byte[] bytes;
        int w, h;
        int x0, y0;
        int color;
        float scale;
        int faces;

        void release() {
            if (bmp != null) bmp.recycle();
            bmp = null;
            bytes = null;
        }
    }

    /**
     * A glyph key's horizontal quarter-pixel phase (bits 26..27: text.mbt glyph_col_sub) in pixels: how far right of
     * the whole pixel column its quad is put on a glyph at it is drawn (win_text.cpp's sub_dx, the same).
     */
    static final int SUB_COUNT = 4, SUB_ALL = 0x0F;

    static float subDx(int sub) {
        switch (sub) {
            case 1: return 0.25f;
            case 2: return -0.5f;
            case 3: return -0.25f;
            default: return 0f;
        }
    }

    /** A glyph key's phase (its bits 26..27), 0 for a key of none. */
    static int glyphSub(int fullKey) {
        int sub = fullKey >= 0 ? (fullKey >>> 26) & 7 : 0;
        return sub < SUB_COUNT ? sub : 0;
    }

    /**
     * A glyph put in an atlas this frame (colour glyphs' or the words'), its picture to be uploaded there (flush); or
     * (pages > 0) the atlas made that many pages, between the glyphs put before and after (atlasPages).
     */
    static final class Placed {
        final Bitmap bmp;
        byte[] bytes;
        final int w, h, x, y;
        final boolean colour;
        int pages;
        // GL thread, on the first glyph of each prepared row only. Zero means there is no row to write.
        int rowEnd, rowHeight;

        Placed(byte[] bytes, Bitmap bmp, int w, int h, int x, int y, boolean colour) {
            this.bytes = bytes;
            this.bmp = bmp;
            this.w = w;
            this.h = h;
            this.x = x;
            this.y = y;
            this.colour = colour;
        }

        void release() {
            if (bmp != null) bmp.recycle();
            bytes = null;
        }
    }

    /** A colour glyph's place across is this far past its place in colour glyphs' atlas (android_host.c MB_ATLAS_COLOR_U). */
    static final int COLOUR_U = 16384;

    /**
     * A page's side of the words' atlas and of colour glyphs' (gles_render.h MB_ATLAS, MB_ATLAS_COLOR): a glyph on page
     * p is p sides down past its place on it.
     */
    static final int ATLAS_SIDE = 4096, COLOUR_ATLAS_SIDE = 1024;

    /**
     * A font's clusters and their keys: by the cluster, and a cluster of one UTF-16 unit (a letter, a Han ideograph, a
     * mark of the full width: nearly every one) by that unit too, a page of 256 at a time (-1: none yet), its key found
     * with no string made and none hashed. Also caches exact Minikin layout-piece advances via {@link TextPieces}. Made
     * anew as the generation of the face slot its style names moves on ({@code slotGen}: a face tried out changed).
     */
    static final class Clusters extends ClusterKeys.Font {
        final int slotGen;
        // (the app's thread's alone: a thread shaping off it keeps piece advances of its own, ShapeScratch)
        final TextPieces.FontCache pieces = new TextPieces.FontCache();

        Clusters(int slotGen, int epoch) {
            super(epoch);
            this.slotGen = slotGen;
        }
    }

    /** What makes a cluster's entry (ClusterKeys' Make). */
    static final ClusterKeys.Make<Entry> MAKE = Entry::new;

    static final class PaintMeasurer implements TextPieces.Measurer {
        Paint paint;
        boolean paused;
        // (a thread shaping off the app's never holds the threads ahead up: only the app's thread's shaping does)
        final boolean pausesAhead;

        PaintMeasurer(boolean pausesAhead) {
            this.pausesAhead = pausesAhead;
        }

        @Override
        public void measure(char[] text, int start, int count, float[] outAdv, int outOffset) {
            // Pause once on the first cache miss. Cached pieces never take the queue lock.
            if (pausesAhead && !paused) {
                paused = true;
                ahead.beginShape();
            }
            paint.getTextRunAdvances(text, start, count, start, count, false, outAdv, outOffset);
        }

        void end() {
            paint = null;
            if (paused) {
                paused = false;
                ahead.endShape();
            }
        }
    }

    /**
     * Measure {@code chars[start..end)} with {@code Paint.getTextRunAdvances}, splitting before any
     * {@link TextPieces#isStickyBreakAt} boundary so Minikin resets to the primary font and advances match {@link #draw}.
     */
    static void measureRunNoSticky(Paint p, char[] chars, int start, int end, boolean isRtl, float[] adv) {
        int segStart = start;
        for (int i = start + 1; i < end; i++) {
            if (TextPieces.isStickyBreakAt(chars, segStart, i)) {
                int len = i - segStart;
                p.getTextRunAdvances(chars, segStart, len, segStart, len, isRtl, adv, segStart);
                segStart = i;
            }
        }
        int len = end - segStart;
        if (len > 0) {
            p.getTextRunAdvances(chars, segStart, len, segStart, len, isRtl, adv, segStart);
        }
    }

    static final TextPieces textPieces = new TextPieces();
    static final PaintMeasurer paintMeasurer = new PaintMeasurer(true);

    /**
     * The glyph keys' lock: taken to add a key (a cluster not seen before in its font, on any thread that shapes) and
     * to forget them all (keysSweep), never to find one. Lock order: {@code MBText.class -> KEY_LOCK -> ahead.lock};
     * never make a typeface or paint ({@link #typeface}, {@link #paintIn}) holding it.
     */
    static final Object KEY_LOCK = new Object();
    // each font's clusters (fontKey: its size, weight and style), found by any thread that shapes, made under KEY_LOCK
    static final ConcurrentHashMap<Long, Clusters> keys = new ConcurrentHashMap<>();
    static final KeyTable<Entry> entries = new KeyTable<>(KEY_LOCK);
    static final HashMap<Long, Paint> paints = new HashMap<>();
    static long lastPaintKey;
    static Paint lastPaint;
    static long lastClustersKey;
    static Clusters lastClusters;
    static final ArrayList<Placed> placed = new ArrayList<>();
    // (read by the threads shaping off the app's: what they shaped in a generation gone is dropped, shapeDetached)
    static volatile int generation;
    /** Moves on as any face changes, a face tried out included (what a thread shaping off the app's made in it, dropped). */
    static volatile int faceEpoch;
    // the glyph drawn last (glyph), its picture until it is put in its atlas (glyphPut), and whether it is in colours
    static int heldKey = -1;
    static Bitmap held;
    static byte[] heldBytes;
    static int heldW, heldH;
    static boolean heldColour;
    // moves on as the faces change: what was drawn in them before is drawn again (read by the threads ahead too:
    // typeface)
    static volatile int faces;
    /**
     * What shaping takes each time, kept by each thread that shapes: the app's ({@link #uiShape}) and each thread shaping
     * off it (its own, {@link #detachedScratch}: its paints, its piece advances, its grapheme iterator and buffers; only
     * the glyph keys are shared, {@link #entries} and {@link #keys}).
     */
    static final class ShapeScratch {
        float[] adv = new float[1024];
        char[] chars = new char[1024];
        final BreakIterator graphemes = BreakIterator.getCharacterInstance();
        final TextPieces pieces;
        final PaintMeasurer measurer;
        final boolean detached;
        final Path inkPath = new Path();
        final RectF ink = new RectF();
        final Rect inkFallback = new Rect();
        // (a detached thread's own: its paints and each font's piece advances, made anew as the faces or keys change)
        final HashMap<Long, Paint> paints = new HashMap<>();
        final HashMap<Long, TextPieces.FontCache> fonts = new HashMap<>();
        int madeFaceEpoch = -1;
        int madeKeyEpoch = -1;
        // (a key of a table forgotten since this shape began: shapeIn says -1)
        boolean stale;
        float madeScale = -1;

        ShapeScratch(TextPieces pieces, PaintMeasurer measurer, boolean detached) {
            this.pieces = pieces;
            this.measurer = measurer;
            this.detached = detached;
        }
    }

    static final ShapeScratch uiShape = new ShapeScratch(textPieces, paintMeasurer, false);
    /** A detached thread's piece tables: no more than this many fonts' (each 1024 slots). */
    static final int DETACHED_PIECE_TABLES = 16;
    static final ThreadLocal<ShapeScratch> detachedScratch = ThreadLocal.withInitial(
            () -> new ShapeScratch(new TextPieces(DETACHED_PIECE_TABLES), new PaintMeasurer(false), true));

    /**
     * What drawing a glyph takes each time (draw), kept by each thread that draws (the app's: `mine`; each thread ahead
     * its own): a reusable canvas for oversized/colour bitmaps, two tiered persistently-bound ALPHA_8 scratch bitmaps
     * (48x64 for typical body/code glyphs and 96x96 for headings) to avoid per-glyph setBitmap JNI overhead and cut
     * copyPixelsToBuffer bandwidth by 3x, and the pixel buffers. A lazy 96x96 ARGB_8888 bitmap and its canvas
     * serve small colour glyphs and checks for high contrast outlines. Only independently owned bitmaps can leave this thread.
     */
    static final class Scratch {
        static final int SMALL_W = 48;
        static final int SMALL_H = 64;
        static final int ALPHA_SIZE = 96;
        static final int COLOR_SIZE = 96;
        final Canvas canvas = new Canvas();
        final int[] trimMetrics = new int[8];
        final Rect trimSrc = new Rect(), trimDst = new Rect();
        ByteBuffer largeAlphaBuf;
        int[] px = new int[1024];
        Bitmap smallAlphaBmp;
        Canvas smallAlphaCanvas;
        ByteBuffer smallAlphaBuf;
        int smallAlphaStride;
        Bitmap alphaBmp;
        Canvas alphaCanvas;
        ByteBuffer alphaBuf;
        int alphaStride;
        // A hint for this thread's next plain glyph. Each glyph is checked on its own.
        boolean lastOutlined;
        Bitmap colorBmp;
        Canvas colorCanvas;
        Paint clearPaint;

        private void ensureClear() {
            if (clearPaint == null) {
                clearPaint = new Paint();
                clearPaint.setXfermode(new PorterDuffXfermode(PorterDuff.Mode.CLEAR));
            }
        }

        void initSmallAlpha() {
            ensureClear();
            Bitmap bmp = Bitmap.createBitmap(SMALL_W, SMALL_H, Bitmap.Config.ALPHA_8);
            smallAlphaStride = bmp.getRowBytes();
            smallAlphaBuf = ByteBuffer.allocate(smallAlphaStride * SMALL_H);
            smallAlphaCanvas = new Canvas(bmp);
            smallAlphaBmp = bmp;
        }

        void initAlpha() {
            ensureClear();
            Bitmap bmp = Bitmap.createBitmap(ALPHA_SIZE, ALPHA_SIZE, Bitmap.Config.ALPHA_8);
            alphaStride = bmp.getRowBytes();
            alphaBuf = ByteBuffer.allocate(alphaStride * ALPHA_SIZE);
            alphaCanvas = new Canvas(bmp);
            alphaBmp = bmp;
        }

        void initColor() {
            ensureClear();
            Bitmap bmp = Bitmap.createBitmap(COLOR_SIZE, COLOR_SIZE, Bitmap.Config.ARGB_8888);
            colorCanvas = new Canvas(bmp);
            colorBmp = bmp;
        }
    }

    // (the app's thread's)
    static final Scratch mine = new Scratch();
    /** App-thread-only deferred extra-phase queue for moved glyphs during foreground paint (flushed in {@link #flushAhead}). */
    static final ArrayList<Entry> fgPending = new ArrayList<>();
    static boolean aheadPaintActive;

    /**
     * What was drawn before is gone (a new surface, its atlas empty; the faces or the scale changed): drawn again as it
     * is asked for. What was measured is kept (the piece advances: a font's own, at its scale and in the faces of then,
     * forgotten as either moves on, never by a new GL context), so the words laid out again as the app comes back cost
     * no getTextRunAdvances call.
     */
    static void reset() {
        generation++;
        fgPending.clear();
        if (aheadPaintActive) {
            aheadPaintActive = false;
            ahead.flushPending(null, 0f, 0, 0);
        }
        dropHeld();
        dropPlaced();
        // (the new context's atlases one page each, said before anything is put for it)
        Native.atlasReset();
    }

    /** A font's key: its size's bits, its weight and its style. */
    static long fontKey(float size, int weight, int style) {
        return TextFaces.fontKey(size, weight, style);
    }

    /** The face of style bits: 2 the monospaced (code) face, 4 the serif one (Noto Serif, its CJK for Han), else the system's. */
    static Typeface face(int style) {
        return (style & 2) != 0 ? Typeface.MONOSPACE : (style & 4) != 0 ? Typeface.SERIF : Typeface.DEFAULT;
    }

    /** The faces given (faceAdd, style.mbt): each a list of font files (a File, or a direct ByteBuffer of one) and the weight each is for (0: variable). */
    static final int FACES = TextFaces.FACES;
    static final int FACE_TRY = TextFaces.FACE_TRY;
    @SuppressWarnings("unchecked")
    static final ArrayList<Object>[] faceFiles = new ArrayList[FACES];
    @SuppressWarnings("unchecked")
    static final ArrayList<Integer>[] faceWeights = new ArrayList[FACES];
    /** The faces set with their ligatures off (faceSetLigatures: a code face's, its letters as typed). */
    static final boolean[] faceNoLig = new boolean[FACES];
    /** Declared OpenType feature CSV per slot (no host default on Android when undeclared). */
    static final boolean[] faceFeatSet = new boolean[FACES];
    static final String[] faceFeatSpec = new String[FACES];
    /**
     * Each face slot's generation: moves on as a face tried out ({@link #FACE_TRY} to 31) changes, what was measured
     * and drawn in it alone forgotten (clusters, draw, the threads ahead); the app's thread's.
     */
    static final int[] faceGen = new int[FACES];
    /**
     * The face each face falls back to for a character it has none of, ahead of the system's (faceSetFallback: a code
     * face missing a symbol drawn in another code face given), 0 none.
     */
    static final int[] faceFallback = new int[FACES];
    private static final TextFaces.Given GIVEN = MBText::given;

    /** The face a style is set in (TextFaces.faceId): the one it names; else code's; the serif's the system's; what people wrote's; the app's words'; 0 none. */
    static int faceId(int style) {
        return TextFaces.faceId(style, GIVEN);
    }

    /** The generation of the face slot a style names (0: none named, faceGen[0] never moves). */
    static int slotGen(int style) {
        return faceGen[TextFaces.slotOf(style)];
    }

    static boolean given(int f) {
        return faceFiles[f] != null && !faceFiles[f].isEmpty();
    }

    /** A font of a file or its bytes at a weight and slant (a variable one at the weight itself). */
    static android.graphics.fonts.Font font(Object src, int weight, int fileWeight, boolean italic) throws java.io.IOException {
        android.graphics.fonts.Font.Builder b = src instanceof File
            ? new android.graphics.fonts.Font.Builder((File) src)
            : new android.graphics.fonts.Font.Builder(((ByteBuffer) src).duplicate());
        if (fileWeight == 0) b.setFontVariationSettings("'wght' " + weight);
        return b.setWeight(fileWeight == 0 ? weight : fileWeight)
            .setSlant(italic ? android.graphics.fonts.FontStyle.FONT_SLANT_ITALIC : android.graphics.fonts.FontStyle.FONT_SLANT_UPRIGHT)
            .build();
    }

    /** Face `f` at a weight as a family of one font: its file for the nearest weight (a variable one at the weight itself). */
    static android.graphics.fonts.FontFamily faceFamily(int f, int weight, boolean italic) throws java.io.IOException {
        int best = 0, bestd = Integer.MAX_VALUE;
        for (int i = 0; i < faceWeights[f].size(); i++) {
            int w = faceWeights[f].get(i);
            int d = w == 0 ? 0 : Math.abs(w - weight);
            if (d < bestd) {
                bestd = d;
                best = i;
            }
        }
        android.graphics.fonts.Font font = font(faceFiles[f].get(best), weight, faceWeights[f].get(best), italic);
        return new android.graphics.fonts.FontFamily.Builder(font).build();
    }

    /**
     * Face `f` at a weight: its file for the nearest weight; what it lacks in the face it falls back to where that is
     * given (faceSetFallback), then (Han, emoji) in the system's (null: unreadable). Its lines measured by its own.
     */
    static Typeface faceTypeface(int f, int weight, boolean italic) {
        try {
            Typeface.CustomFallbackBuilder b = new Typeface.CustomFallbackBuilder(faceFamily(f, weight, italic));
            int fb = faceFallback[f];
            if (TextFaces.isSlot(fb) && fb != f && given(fb)) {
                try {
                    b.addCustomFallback(faceFamily(fb, weight, italic));
                } catch (Exception e) {
                    // (its file unreadable now: the system's after the face's own, as without one)
                }
            }
            return b
                .setStyle(new android.graphics.fonts.FontStyle(weight, italic ? android.graphics.fonts.FontStyle.FONT_SLANT_ITALIC : android.graphics.fonts.FontStyle.FONT_SLANT_UPRIGHT))
                .setSystemFallback((f == 3) ? "monospace" : "sans-serif")
                .build();
        } catch (Exception e) {
            return null;
        }
    }

    /**
     * The style bits a typeface is chosen by (faceId, face, the slant): the face named (0x1F00), code's (2), the serif
     * one (4), what people wrote (16), italic (1). Not letter spacing (8), tabular digits (32), narrow marks (64) or
     * diagonal fractions (128), which are the paint's font features, nor the size, the paint's too: fonts of every size
     * and feature share one.
     */
    static final int TYPEFACE_STYLE = TextFaces.TYPEFACE_STYLE;

    /** A typeface's key: the faces' generation, the style bits it is chosen by and its weight. */
    static long typefaceKey(int facesGen, int style, int weight) {
        return TextFaces.typefaceKey(facesGen, style, weight);
    }

    /**
     * Each typeface made (typeface), by typefaceKey, in the faces of now (let go as they change: facesChanged). Read
     * with no lock: a typeface is made once (a font file read and its tables parsed, milliseconds), not for every
     * paint, and the threads ahead making their paints never hold the app's thread up making its own.
     */
    static final ConcurrentHashMap<Long, Typeface> typefaces = new ConcurrentHashMap<>();

    /**
     * The typeface a style is drawn in at a weight: its face given, else the system's (face). On either thread: the
     * faces given are changed on the app's thread, under MBText's lock, which one not made yet is made under (where the
     * faces are as they are now, and kept only in them).
     */
    static Typeface typeface(int style, int weight) {
        Typeface t = typefaces.get(typefaceKey(faces, style, weight));
        return t != null ? t : typefaceMade(style, weight);
    }

    static synchronized Typeface typefaceMade(int style, int weight) {
        long k = typefaceKey(faces, style, weight);
        Typeface t = typefaces.get(k);
        if (t != null) return t;
        int f = faceId(style);
        Typeface given = f > 0 ? faceTypeface(f, weight, (style & 1) != 0) : null;
        t = given != null ? given : Typeface.create(face(style), weight, (style & 1) != 0);
        typefaces.put(k, t);
        return t;
    }

    static synchronized boolean take(int f, Object src, int weight) {
        if (!TextFaces.isSlot(f)) return false;
        // one Android can read as a font, or none taken
        try {
            font(src, weight == 0 ? 400 : weight, weight, false);
        } catch (Exception e) {
            return false;
        }
        facesChanging();
        if (faceFiles[f] == null) {
            faceFiles[f] = new ArrayList<>();
            faceWeights[f] = new ArrayList<>();
        }
        faceFiles[f].add(src);
        faceWeights[f].add(weight);
        faceChanged(f);
        return true;
    }

    static boolean faceAdd(int f, String path, int weight) {
        return take(f, new File(path), weight);
    }

    static boolean faceAddBytes(int f, byte[] data, int weight) {
        ByteBuffer b = ByteBuffer.allocateDirect(data.length);
        b.put(data);
        b.flip();
        return take(f, b, weight);
    }

    static synchronized void faceClear(int f) {
        if (!TextFaces.isSlot(f)) return;
        faceNoLig[f] = false;
        boolean hadFeat = faceFeatSet[f];
        faceFeatSet[f] = false;
        faceFeatSpec[f] = null;
        boolean hadFallback = faceFallback[f] != 0;
        faceFallback[f] = 0;
        boolean had = given(f);
        if (!had && !hadFeat && !hadFallback) return;
        facesChanging();
        if (had) {
            faceFiles[f].clear();
            faceWeights[f].clear();
        }
        faceChanged(f);
    }

    /**
     * What face `f` falls back to for a character it has none of (@hostapi.face_set_fallback): `fallback`, another face,
     * 0 none; what was measured and drawn in it (and in what falls back to it) forgotten.
     */
    static synchronized void faceSetFallback(int f, int fallback) {
        if (!TextFaces.isSlot(f)) return;
        int next = TextFaces.normalizeFallback(f, fallback);
        if (faceFallback[f] == next) return;
        facesChanging();
        faceFallback[f] = next;
        faceChanged(f);
    }

    /** Face `f`'s ligatures on or off (@hostapi.face_set_ligatures): what was measured and drawn in it forgotten. */
    static synchronized void faceSetLigatures(int f, boolean on) {
        if (!TextFaces.isSlot(f)) return;
        boolean noLig = !on;
        if (faceNoLig[f] == noLig) return;
        facesChanging();
        faceNoLig[f] = noLig;
        faceChanged(f);
    }

    /** Face `f`'s declared OpenType feature CSV (@hostapi.face_set_features): `declared != 0` replaces slot features. */
    static synchronized void faceSetFeatures(int f, int declared, String spec) {
        if (!TextFaces.isSlot(f)) return;
        boolean nextSet = declared != 0;
        String nextSpec = nextSet && spec != null ? spec : "";
        boolean same = faceFeatSet[f] == nextSet && (!nextSet || nextSpec.equals(faceFeatSpec[f] != null ? faceFeatSpec[f] : ""));
        if (same) return;
        facesChanging();
        faceFeatSet[f] = nextSet;
        faceFeatSpec[f] = nextSet ? nextSpec : null;
        faceChanged(f);
    }

    /**
     * What was measured and drawn before face {@code f} changed: forgotten. A face tried out ({@link #FACE_TRY} to 31):
     * only what is in it (its paints and typefaces let go, {@link TextFaces#forget}; its slot's generation moves on:
     * its clusters, their keys and piece advances made anew, its glyphs drawn again, what is asked ahead of it
     * dropped), every other face's paints, typefaces, glyphs, keys and atlas kept, so trying a face never lays out and
     * draws every word again. Any other: everything (the faces' generation moves on; the UI
     * layer drops its glyphs as the generation moves on).
     * Lock order: {@code MBText.class -> ahead.lock}. Never call {@link #typeface} or {@link #paintIn} while holding
     * {@code ahead.lock}.
     */
    static void faceChanged(int f) {
        facesChanging();
        // (what falls back to it changes with it: a face tried out alone, any other as a change of every face)
        long deps = TextFaces.fallbackDependents(f, faceFallback);
        if ((deps & 1L) != 0) f = 0;
        TextFaces.forget(f, paints, typefaces);
        if (TextFaces.isTry(f)) {
            // (only its own paints, typefaces and clusters: those of every other face kept)
            forgetTry(f);
            for (int s = TextFaces.FACE_TRY; s < FACES; s++) {
                if ((deps & (1L << s)) == 0) continue;
                TextFaces.forget(s, paints, typefaces);
                forgetTry(s);
            }
            facesChanged_();
            return;
        }
        lastPaint = null;
        lastClusters = null;
        faces++;
        forgetAhead();
        reset();
        keysStale = true;
        facesChanged_();
    }

    static void facesChanged() {
        faceChanged(0);
    }

    /** (faceChanged's) face tried out `f`'s last paint and clusters let go, its slot's generation moved on. */
    private static void forgetTry(int f) {
        if (lastPaint != null && TextFaces.fontKeySlot(lastPaintKey) == f) lastPaint = null;
        if (lastClusters != null && TextFaces.fontKeySlot(lastClustersKey) == f) lastClusters = null;
        faceGen[f]++;
    }

    /**
     * The faces begin to change ({@link #faceEpoch} odd till {@link #facesChanged_}): a thread shaping off the app's
     * that sees it odd as it begins, or moved on as it ends, drops what it shaped (shapeDetached). On the app's thread,
     * under MBText's lock where a face's files change.
     */
    static void facesChanging() {
        if ((faceEpoch & 1) == 0) faceEpoch = faceEpoch + 1;
    }

    static void facesChanged_() {
        faceEpoch = faceEpoch + ((faceEpoch & 1) != 0 ? 1 : 2);
    }

    static Paint paint(float size, int weight, int style) {
        long k = fontKey(size, weight, style);
        Paint p = lastPaint;
        if (p != null && lastPaintKey == k) return p;
        p = paintIn(paints, size, weight, style);
        lastPaintKey = k;
        lastPaint = p;
        return p;
    }

    /** The paint of a font at a size in pixels, kept in `paints` (the app's thread's, or the thread ahead's). */
    static Paint paintIn(HashMap<Long, Paint> paints, float size, int weight, int style) {
        long k = fontKey(size, weight, style);
        Paint p = paints.get(k);
        if (p == null) {
            p = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.SUBPIXEL_TEXT_FLAG);
            p.setTypeface(typeface(style, weight));
            p.setTextSize(size);
            // ligatures as the system draws them: shape() tells the app which clusters a ligature covers; none for
            // words with letter spacing (style & 8), each cluster spaced on its own; digits all one width where
            // style & 32 (style.mbt style_tabular); a CJK face's marks narrow among Latin letters where style & 64
            // (style_proportional); fractions set diagonally where style & 128 (hostapi style_diagonal_fractions)
            // (a face set with its ligatures off: none of them, nor contextual alternates)
            int f = faceId(style);
            boolean featSet = f > 0 && faceFeatSet[f];
            String featSpec = featSet ? faceFeatSpec[f] : null;
            boolean noLig = f > 0 && faceNoLig[f];
            String features = TextFaces.fontFeatureSettings(featSet, featSpec, noLig, style);
            if (!features.isEmpty()) p.setFontFeatureSettings(features);
            p.setColor(Color.WHITE);
            paints.put(k, p);
        }
        return p;
    }

    static int atlasGeneration() {
        flushAhead();
        keysSweep();
        return generation;
    }

    /** The most glyph keys kept (each a cluster of a size, weight and style ever shaped) before all are forgotten. */
    static final int KEYS_MOST = 65536;
    /** The faces changed since the keys were last forgotten (the app's thread's). */
    static boolean keysStale;

    /**
     * The glyphs' keys and what each is of forgotten (the faces changed, or more than KEYS_MOST of them: a run left
     * open on changing text growing them without end), the generation moved on. Only where the app reads the generation
     * (text.mbt text_arrive, as a frame starts: what it shaped is dropped as it sees it moved; faces.mbt
     * words_forgotten, what it shaped dropped just before), never where it may still draw by a key made before (a face
     * given in a frame); a key past the table draws nothing (glyph). What is asked ahead of the old entries is let go
     * of: what a thread ahead draws of one now it recycles as it is done (`skip`), counted in aheadCount till then.
     */
    static void keysSweep() {
        if (!keysStale && entries.size() <= KEYS_MOST) return;
        keysStale = false;
        fgPending.clear();
        aheadPaintActive = false;
        ahead.forget(entries);
        synchronized (KEY_LOCK) {
            // (first: a thread shaping off the app's sees the generation moved on as it ends, whatever it added)
            generation++;
            keys.clear();
            entries.clear();
        }
        textPieces.clearAll();
        lastClusters = null;
        dropHeld();
    }

    /** Pixels a point: text is measured at the size it is drawn in on the screen. */
    static float density() {
        float offscreen = scale;
        return offscreen > 0 ? offscreen : MBView.appDensity;
    }

    /** Offscreen renderer's: the text at a draw list's scale, not the screen's (android_host.c mb_render_init_offscreen). */
    static volatile float scale;

    static void setScale(float s) {
        scale = s;
        forgetAhead();
        reset();
    }

    private static void forgetAhead() {
        fgPending.clear();
        aheadPaintActive = false;
        ahead.forget(entries);
    }

    /** App thread, before the first frame at the new density (the GL thread in ONE mode). */
    static void densityChanged() {
        // The generation makes UI remeasure words and place glyphs afresh. Advances already key on scale,
        // paints on pixel size, and cluster keys on font and text. Keep atlas pages and queued uploads so
        // the GL thread can still draw an older frame before taking the new frame with its new glyphs.
        generation++;
        forgetAhead();
        dropHeld();
    }

    /** A Han ideograph: what the font Chinese words fall back to is measured by. */
    private static final String HAN = "国";

    /**
     * The font's cap height in points (android_host.c mb_host_font_cap_height): an H's outline top over its baseline,
     * not rounded to pixels as getTextBounds is (a Paint's metrics carry no cap height); -1 where it draws no H. Asked
     * once a font by ui (text.pion's all_metrics keeps it).
     */
    static double fontCapHeight(double size, int weight, int style) {
        float d = density();
        Paint p = paint((float) size * d, weight, style);
        Path path = new Path();
        p.getTextPath("H", 0, 1, 0f, 0f, path);
        RectF r = new RectF();
        path.computeBounds(r, true);
        return r.top < 0f ? -r.top / d : -1.0;
    }

    /**
     * {@link #fontMetrics} without the font a Han ideograph is drawn in (android_host.c mb_host_font_metrics_base):
     * its ascent and descent -1, asked of fontMetrics once Han is measured, so a start with no Chinese on it measures
     * no Noto Sans CJK run (nor builds a StaticLayout below API 34).
     */
    static void fontMetricsBase(double size, int weight, int style, double[] out) {
        float d = density();
        Paint p = paint((float) size * d, weight, style);
        Paint.FontMetricsInt m = p.getFontMetricsInt();
        out[0] = -m.ascent / d;
        out[1] = m.descent / d;
        out[2] = Math.round(size * 1.42);
        out[3] = -1;
        out[4] = -1;
        // lines set on whole pixels, as StaticLayout sets them
        out[5] = 1;
    }

    static void fontMetrics(double size, int weight, int style, double[] out) {
        // in whole pixels, as android.text.StaticLayout (and so Compose) sets a line by them
        float d = density();
        Paint p = paint((float) size * d, weight, style);
        Paint.FontMetricsInt m = p.getFontMetricsInt();
        out[0] = -m.ascent / d;
        out[1] = m.descent / d;
        out[2] = Math.round(size * 1.42);
        // the font a Han ideograph is drawn in (Noto Sans CJK, taller than the Latin face): a line with Chinese in it is
        // measured by the taller of the two, as StaticLayout's fallback line spacing does
        if (Build.VERSION.SDK_INT >= 34) {
            Paint.FontMetricsInt c = new Paint.FontMetricsInt();
            p.getFontMetricsInt(HAN, 0, HAN.length(), 0, HAN.length(), false, c);
            out[3] = -c.ascent / d;
            out[4] = c.descent / d;
        } else {
            // the text-run getFontMetricsInt is API 34's (below it: NoSuchMethodError, the app aborted as it started);
            // StaticLayout's fallback line spacing gives the taller of the two directly
            StaticLayout l = StaticLayout.Builder.obtain(HAN, 0, HAN.length(), new TextPaint(p), 1 << 20)
                    .setIncludePad(false).setUseLineSpacingFromFallbacks(true).build();
            out[3] = -l.getLineAscent(0) / d;
            out[4] = l.getLineDescent(0) / d;
        }
        // lines set on whole pixels, as StaticLayout sets them
        out[5] = 1;
    }

    static final int SCAN_UNITS = TextPieces.SCAN_UNITS;
    static final int SCAN_MONO_ASCII = TextPieces.SCAN_MONO_ASCII;
    static final int SCAN_TAB = TextPieces.SCAN_TAB;

    static int shape(String text, double size, int weight, int style, double[] out) {
        int k = shapeIn(uiShape, text, size, weight, style, out);
        return k < 0 ? 0 : k;
    }

    /**
     * Text shaped as {@link #shape} shapes it, on any thread, with `sc` its own (the app's thread's: uiShape; a thread
     * off it: its detachedScratch): the same clusters, advances and keys from the same code. -1 where a key it would
     * give is of a table forgotten since it began (a thread off the app's alone: keysSweep on the app's).
     */
    static int shapeIn(ShapeScratch sc, String text, double size, int weight, int style, double[] out) {
        // measured in pixels, as the screen has them (at the size in points the font's hinting rounds each
        // advance to a whole point: a long word came out a few points wider than the system draws it)
        int n = text.length();
        if (n == 0) return 0;
        float d = density();
        float fsize = (float) size;
        if (sc.adv.length < n) sc.adv = new float[n * 2];
        if (sc.chars.length < n) sc.chars = new char[n * 2];
        float[] adv = sc.adv;
        char[] chars = sc.chars;
        text.getChars(0, n, chars, 0);
        Clusters font = sc.detached ? clustersDetached(fsize, weight, style) : clusters(fsize, weight, style);
        if (font == null) return -1;
        TextPieces.FontCache fc = piecesOf(sc, font, fsize, weight, style, d);
        sc.stale = false;
        int flags = TextPieces.scanChars(chars, n);
        boolean units = (flags & SCAN_UNITS) != 0;
        int cap = out.length / 4;
        // Verified uniform monospaced ASCII fast path (zero JNI calls for both cold and warm code blocks once lazily
        // verified after 6 calls on a style & 2 font without diagonal fractions).
        if ((flags & SCAN_MONO_ASCII) != 0 && (style & 2) != 0 && (style & 128) == 0) {
            sc.pieces.ensureFresh(fc, d, faces);
            if (fc.monoAsciiState == 0) {
                if (fc.shapeCalls < 6) {
                    fc.shapeCalls++;
                } else {
                    sc.measurer.paint = paintOf(sc, fsize * d, weight, style);
                    try {
                        sc.pieces.probeMonoAscii(sc.measurer, fc);
                    } finally {
                        sc.measurer.end();
                    }
                }
            }
            if (fc.monoAsciiState == 1) {
                float advPt = fc.monoAdv / d;
                float nlAdvPt = fc.monoNlAdv / d;
                int limit = Math.min(n, cap);
                for (int i = 0; i < limit; i++) {
                    char c = chars[i];
                    int base = i * 4;
                    out[base] = i;
                    out[base + 1] = 1;
                    if (c == '\n') {
                        adv[i] = nlAdvPt;
                        out[base + 2] = 0.0;
                        out[base + 3] = -1;
                    } else if (c == ' ') {
                        adv[i] = advPt;
                        out[base + 2] = advPt;
                        out[base + 3] = -1;
                    } else {
                        adv[i] = advPt;
                        out[base + 2] = advPt;
                        out[base + 3] = uk(sc, font, c, fsize, weight, style);
                    }
                }
                for (int i = limit; i < n; i++) {
                    adv[i] = chars[i] == '\n' ? nlAdvPt : advPt;
                }
                return sc.stale ? -1 : limit;
            }
        }
        Paint p = paintOf(sc, fsize * d, weight, style);
        // a run at a time in its own direction (shaped left to right, Arabic came out in letters that do not join,
        // wider than the system draws the word); any pure LTR run reuses cached Minikin layout-piece advances
        // (isolated 1-char pieces and multi-char words) even when non-unit clusters (emoji, combining marks) appear
        // elsewhere in the run
        if (!units && Bidi.requiresBidi(chars, 0, n)) {
            if (!sc.detached) ahead.beginShape();
            try {
                Bidi b = new Bidi(chars, 0, null, 0, n, Bidi.DIRECTION_DEFAULT_LEFT_TO_RIGHT);
                for (int r = 0; r < b.getRunCount(); r++) {
                    int rs = b.getRunStart(r), rl = b.getRunLimit(r) - rs;
                    measureRunNoSticky(p, chars, rs, rs + rl, (b.getRunLevel(r) & 1) != 0, adv);
                }
            } finally {
                if (!sc.detached) ahead.endShape();
            }
        } else {
            measurePieces(sc, p, fc, chars, n, d, units);
        }
        // tabs to the next stop, as android.text.Layout puts them (every 20 pixels from the line's start)
        if ((flags & SCAN_TAB) != 0) {
            float x = 0;
            for (int i = 0; i < n; i++) {
                if (chars[i] == '\t') adv[i] = (float) Math.floor((x + 20) / 20) * 20 - x;
                x += adv[i];
            }
        }
        for (int i = 0; i < n; i++) adv[i] /= d;
        if (units) {
            int limit = Math.min(n, cap);
            int prevKey = -1;
            for (int i = 0; i < limit; i++) {
                double a = adv[i];
                char c = chars[i];
                int key;
                if (c == '\n') {
                    a = 0;
                    key = -1;
                } else if (c == ' ' || c == '\t') {
                    key = -1;
                } else if (a == 0 && i > 0 && prevKey != -1) {
                    key = -2;
                } else {
                    key = uk(sc, font, c, fsize, weight, style);
                }
                int base = i * 4;
                out[base] = i;
                out[base + 1] = 1;
                out[base + 2] = a;
                out[base + 3] = key;
                prevKey = key;
            }
            return sc.stale ? -1 : limit;
        }
        // Emit safe standalone unit clusters directly in O(1), and only invoke ICU BreakIterator on contiguous
        // non-unit spans bounded on both sides by unconditional (unitChar, unitChar) UAX #29 boundaries.
        int k = 0;
        int i = 0;
        while (i < n && k < cap) {
            if (TextPieces.isUnitChar(chars[i]) && (i + 1 >= n || TextPieces.isUnitChar(chars[i + 1]))) {
                double a = adv[i];
                char c = chars[i];
                int key;
                if (c == '\n') {
                    a = 0;
                    key = -1;
                } else if (c == ' ' || c == '\t') {
                    key = -1;
                } else if (a == 0 && k > 0 && out[(k - 1) * 4 + 3] != -1) {
                    key = -2;
                } else {
                    key = uk(sc, font, c, fsize, weight, style);
                }
                int base = k * 4;
                out[base] = i;
                out[base + 1] = 1;
                out[base + 2] = a;
                out[base + 3] = key;
                k++;
                i++;
                continue;
            }
            int segStart = i;
            int segEnd = i + 1;
            while (segEnd < n && !(TextPieces.isUnitChar(chars[segEnd - 1]) && TextPieces.isUnitChar(chars[segEnd]))) {
                segEnd++;
            }
            String sub = (segStart == 0 && segEnd == n) ? text : text.substring(segStart, segEnd);
            sc.graphemes.setText(sub);
            int start = sc.graphemes.first();
            for (int end = sc.graphemes.next(); end != BreakIterator.DONE && k < cap;
                    start = end, end = sc.graphemes.next()) {
                int gs = segStart + start;
                int ge = segStart + end;
                double a = 0;
                for (int j = gs; j < ge; j++) a += adv[j];
                char c = chars[gs];
                int key;
                if (c == '\n') {
                    a = 0;
                    key = -1;
                } else if (c == ' ' || c == '\t') {
                    key = -1;
                } else if (a == 0 && k > 0 && out[(k - 1) * 4 + 3] != -1) {
                    // no advance of its own: the shaper drew it as part of the glyph before it, a ligature ("fl"),
                    // whose whole advance Paint puts on its first letter; the UI layer draws the ligature from that one
                    key = -2;
                } else if (ge - gs == 1) {
                    key = uk(sc, font, c, fsize, weight, style);
                } else {
                    key = ik(sc, font, text.substring(gs, ge), fsize, weight, style);
                }
                int base = k * 4;
                out[base] = gs;
                out[base + 1] = ge - gs;
                out[base + 2] = a;
                out[base + 3] = key;
                k++;
            }
            i = segEnd;
        }
        return sc.stale ? -1 : k;
    }

    static void measurePieces(ShapeScratch sc, Paint p, TextPieces.FontCache fc, char[] text, int n, float scale,
            boolean units) {
        sc.measurer.paint = p;
        try {
            sc.pieces.measurePieces(sc.measurer, fc, text, n, sc.adv, scale, faces, units);
        } finally {
            sc.measurer.end();
        }
    }

    static boolean unitClusters(char[] chars, int n) {
        return TextPieces.unitClusters(chars, n);
    }

    /** A font's clusters and their keys (the app's thread's: made anew as its face slot's generation moves on). */
    static Clusters clusters(float size, int weight, int style) {
        int gen = slotGen(style);
        long k = fontKey(size, weight, style);
        Clusters m = lastClusters;
        if (m != null && lastClustersKey == k && m.slotGen == gen) return m;
        m = keys.get(k);
        if (m == null || m.slotGen != gen) {
            Clusters old = m;
            synchronized (KEY_LOCK) {
                // (made meanwhile by a thread shaping off this one, in the slot's generation of now: those keys)
                Clusters made = keys.get(k);
                if (made != null && made.slotGen == gen && made != old) {
                    m = made;
                } else {
                    m = new Clusters(gen, entries.epoch());
                    keys.put(k, m);
                }
            }
            // (a face tried out changed since: the old clusters' piece table let go now, not when evicted)
            if (old != null) textPieces.drop(old.pieces);
        }
        lastClustersKey = k;
        lastClusters = m;
        return m;
    }

    /**
     * A font's clusters as a thread off the app's finds them (made under KEY_LOCK where none is yet), or null where
     * its face slot's generation moved on since they were made (the app's thread makes them anew: the shape dropped).
     */
    static Clusters clustersDetached(float size, int weight, int style) {
        int gen = slotGen(style);
        long k = fontKey(size, weight, style);
        Clusters m = keys.get(k);
        if (m != null) return m.slotGen == gen ? m : null;
        synchronized (KEY_LOCK) {
            m = keys.get(k);
            if (m == null) {
                m = new Clusters(gen, entries.epoch());
                keys.put(k, m);
            }
        }
        return m.slotGen == gen ? m : null;
    }

    /** The piece advances `sc` keeps of a font: the app's thread's in its clusters; a detached thread's, its own. */
    static TextPieces.FontCache piecesOf(ShapeScratch sc, Clusters font, float size, int weight, int style, float d) {
        if (!sc.detached) return font.pieces;
        int fe = faceEpoch, ke = entries.epoch();
        if (sc.madeFaceEpoch != fe || sc.madeKeyEpoch != ke || sc.madeScale != d || sc.fonts.size() > 4 * DETACHED_PIECE_TABLES) {
            sc.fonts.clear();
            sc.paints.clear();
            sc.pieces.clearAll();
            sc.madeFaceEpoch = fe;
            sc.madeKeyEpoch = ke;
            sc.madeScale = d;
        }
        long k = fontKey(size, weight, style);
        TextPieces.FontCache fc = sc.fonts.get(k);
        if (fc == null) {
            fc = new TextPieces.FontCache();
            sc.fonts.put(k, fc);
        }
        return fc;
    }

    /** The paint `sc` measures a font in: the app's thread's (paint); a detached thread's own (paintIn). */
    static Paint paintOf(ShapeScratch sc, float size, int weight, int style) {
        return sc.detached ? paintIn(sc.paints, size, weight, style) : paint(size, weight, style);
    }

    /** unitKey for `sc`: a key of a table forgotten since marks the shape stale (drawn as nothing on the app's thread). */
    static int uk(ShapeScratch sc, Clusters font, char c, float size, int weight, int style) {
        int key = ClusterKeys.unitKey(entries, font, c, size, weight, style, MAKE);
        if (key == ClusterKeys.STALE) {
            sc.stale = true;
            return -1;
        }
        return key;
    }

    static int ik(ShapeScratch sc, Clusters font, String cluster, float size, int weight, int style) {
        int key = ClusterKeys.intern(entries, font, cluster, size, weight, style, MAKE);
        if (key == ClusterKeys.STALE) {
            sc.stale = true;
            return -1;
        }
        return key;
    }

    /** The key of the cluster of the one unit `c` in `font`, from its page once it has one (as intern gives it). */
    static int unitKey(Clusters font, char c, float size, int weight, int style) {
        int key = ClusterKeys.unitKey(entries, font, c, size, weight, style, MAKE);
        return key == ClusterKeys.STALE ? -1 : key;
    }

    static int intern(Clusters font, String cluster, float size, int weight, int style) {
        int key = ClusterKeys.intern(entries, font, cluster, size, weight, style, MAKE);
        return key == ClusterKeys.STALE ? -1 : key;
    }

    /** The key of a piece of text drawn whole (a word of a joining script, a ligature). */
    static int textKey(String text, double size, int weight, int style) {
        return intern(clusters((float) size, weight, style), text, (float) size, weight, style);
    }

    /**
     * Text shaped off the app's thread (android_host.c mb_host_shape_detached: a ui::Worker's), as {@link #shape} would
     * shape it now: the same clusters, advances and keys. -1 where it is shaped in what is gone (the glyphs' generation
     * not {@code expectedGen} as it begins or ends, the faces changing or changed, the keys forgotten): nothing kept of
     * it, no key of it ever drawn.
     */
    static int shapeDetached(String text, double size, int weight, int style, double[] out, int expectedGen) {
        if (generation != expectedGen) return -1;
        int fe = faceEpoch;
        if ((fe & 1) != 0) return -1;
        if (!ahead.awaitForegroundIdle()) return -1;
        if (generation != expectedGen || faceEpoch != fe) return -1;
        if (text.isEmpty()) return 0;
        int k;
        try {
            k = shapeIn(detachedScratch.get(), text, size, weight, style, out);
        } catch (RuntimeException e) {
            return -1;
        }
        if (k < 0 || generation != expectedGen || faceEpoch != fe) return -1;
        return k;
    }

    static int glyphInkBBox(String text, double size, int weight, int style, double[] out) {
        return glyphInkBBoxIn(uiShape, text, size, weight, style, out);
    }

    static int glyphInkBBoxDetached(String text, double size, int weight, int style, double[] out, int gen) {
        int epoch = faceEpoch;
        if (out == null || out.length < 7 || generation != gen || (epoch & 1) != 0
                || !ahead.awaitForegroundIdle() || generation != gen || faceEpoch != epoch) return -1;
        int count = glyphInkBBoxIn(detachedScratch.get(), text, size, weight, style, out);
        return generation == gen && faceEpoch == epoch ? count : -1;
    }

    private static int glyphInkBBoxIn(ShapeScratch sc, String text, double size, int weight, int style, double[] out) {
        if (out == null || out.length < 7) return -1;
        if (text.isEmpty()) return 0;
        int count = shapeIn(sc, text, size, weight, style, out);
        if (count <= 0 || count > out.length / 7) return -1;
        int last = 4 * (count - 1);
        if (out[last] + out[last + 1] != text.length()) return -1;
        float scale = density();
        Paint paint = paintOf(sc, (float)size * scale, weight, style);
        for (int i = count - 1; i >= 0; --i) {
            int start = (int)out[4*i], end = start + (int)out[4*i + 1];
            System.arraycopy(out, 4*i, out, 7*i, 3);
            sc.ink.setEmpty();
            int cp = text.codePointAt(start);
            if (!Character.isWhitespace(cp) && !Character.isSpaceChar(cp) && !Character.isISOControl(cp)) {
                sc.inkPath.rewind();
                paint.getTextPath(text, start, end, 0, 0, sc.inkPath);
                if (sc.inkPath.isEmpty()) {
                    paint.getTextBounds(text, start, end, sc.inkFallback);
                    sc.ink.set(sc.inkFallback);
                } else {
                    sc.inkPath.computeBounds(sc.ink, true);
                }
            }
            out[7*i + 3] = sc.ink.left / scale;
            out[7*i + 4] = sc.ink.top / scale;
            out[7*i + 5] = sc.ink.right / scale;
            out[7*i + 6] = sc.ink.bottom / scale;
        }
        return count;
    }

    /**
     * Glyph `fullKey` (its cluster's key and its phase: glyphSub) drawn (ahead, else here), its picture held for
     * glyphPut: in `out` 0, 0 (where it goes is the app's), its size in points (0: nothing to draw), where its top left
     * is from the pen, whether it is in colours of its own. The phases of it not drawn or asked yet asked of the thread
     * ahead, for where its words are moved to next (ui's view_rephase).
     */
    static void glyph(int fullKey, double[] out) {
        for (int i = 0; i < 7; i++) out[i] = 0;
        dropHeld();
        int key = fullKey >= 0 ? fullKey & 0x03FFFFFF : fullKey;
        int sub = glyphSub(fullKey);
        if (key < 0 || key >= entries.size()) return;
        Entry e = entries.get(key);
        if (e == null) return;
        float sc = density();
        int sg = slotGen(e.style);
        Drawn d = ahead.takeDrawn(e, sub, sc, faces, sg);
        if (d == null) {
            aheadPaintActive = true;
            d = draw(e, sc, subDx(sub), paint(e.size * sc, e.weight, e.style), faces, sg, mine);
        }
        if (e.queuedScale != sc || e.queuedFaces != faces || e.queuedGen != generation || e.queuedSlotGen != sg) {
            e.subsQueued = 0;
            e.queuedScale = sc;
            e.queuedFaces = faces;
            e.queuedGen = generation;
            e.queuedSlotGen = sg;
        }
        int bit = 1 << sub;
        boolean moved = e.subsQueued != 0 && (e.subsQueued & bit) == 0;
        e.subsQueued |= bit;
        // Defer extra quarter-pixel phases until frame end (flushAhead) so background workers do not contend
        // on FreeType/Skia locks with active foreground paint.
        if (moved && (SUB_ALL & ~e.subsQueued) != 0) {
            fgPending.add(e);
            aheadPaintActive = true;
        }
        if (d.bytes == null && d.bmp == null) return;
        heldKey = fullKey;
        held = d.bmp;
        heldBytes = d.bytes;
        heldW = d.w;
        heldH = d.h;
        heldColour = d.color != 0;
        out[2] = d.w / sc;
        out[3] = d.h / sc;
        out[4] = d.x0 / sc;
        out[5] = d.y0 / sc;
        out[6] = d.color;
    }

    /**
     * The glyph drawn last put in its atlas, its top left at x, y (a colour glyph's COLOUR_U across past its place in
     * theirs): uploaded with the frame's others (flush).
     */
    static void glyphPut(int key, int x, int y) {
        boolean colour = x >= COLOUR_U;
        if (key != heldKey || (heldBytes == null && held == null) || colour != heldColour) return;
        placed.add(new Placed(heldBytes, held, heldW, heldH, colour ? x - COLOUR_U : x, y, colour));
        held = null;
        heldBytes = null;
        heldKey = -1;
    }

    /**
     * The picture of the glyph drawn last, as glyphPut would put it, into {@code out} as RGBA premultiplied (a mask's
     * colour its cover): what words' halo is blurred from (packages/ui/src/halo.pion). False where none is held or
     * {@code out} is short.
     */
    static boolean glyphPicture(int key, byte[] out) {
        if (key != heldKey || (heldBytes == null && held == null)) return false;
        int n = heldW * heldH;
        if (out.length < n * 4) return false;
        if (heldBytes != null) {
            for (int i = 0; i < n; i++) {
                byte c = heldBytes[i];
                out[i * 4] = c;
                out[i * 4 + 1] = c;
                out[i * 4 + 2] = c;
                out[i * 4 + 3] = c;
            }
        } else if (held.getConfig() == Bitmap.Config.ALPHA_8) {
            // (its own buffer: coverOf's is the GL thread's too, as it uploads what was put (upload), and the two
            // would clear and read each other's)
            int rb = held.getRowBytes();
            ByteBuffer src = ByteBuffer.allocate(rb * heldH);
            held.copyPixelsToBuffer(src);
            for (int y = 0; y < heldH; y++) {
                for (int x = 0; x < heldW; x++) {
                    byte c = src.get(y * rb + x);
                    int o = (y * heldW + x) * 4;
                    out[o] = c;
                    out[o + 1] = c;
                    out[o + 2] = c;
                    out[o + 3] = c;
                }
            }
        } else {
            // (ARGB_8888: premultiplied, as getPixels gives it straight, made premultiplied again)
            int[] argb = new int[n];
            held.getPixels(argb, 0, heldW, 0, 0, heldW, heldH);
            for (int i = 0; i < n; i++) {
                int v = argb[i], a = v >>> 24;
                out[i * 4] = (byte) ((((v >> 16) & 255) * a + 127) / 255);
                out[i * 4 + 1] = (byte) ((((v >> 8) & 255) * a + 127) / 255);
                out[i * 4 + 2] = (byte) (((v & 255) * a + 127) / 255);
                out[i * 4 + 3] = (byte) a;
            }
        }
        return true;
    }

    /**
     * Cover made by the app (a halo: {@code w} by {@code h}, a byte a pixel) put in the words' atlas at x, y (y down its
     * pages, as a glyph's place): uploaded with the frame's glyphs, in order with them (flush). Where it lies is checked
     * by android_host.c's mb_host_atlas_put.
     */
    static void atlasPut(int x, int y, int w, int h, byte[] px) {
        placed.add(new Placed(px, null, w, h, x, y, false));
    }

    /**
     * The atlas (colour glyphs' or the words') made {@code n} pages for what is put after this (android_host.c
     * mb_host_atlas_pages, the app's thread): among the glyphs put, in order. Pages given back ({@code fewer}) are
     * handed to the GL thread at once with what was put before them, so their memory goes though no frame comes.
     */
    static void atlasPages(boolean colour, int n, boolean fewer) {
        Placed op = new Placed(null, null, 0, 0, 0, 0, colour);
        op.pages = n;
        placed.add(op);
        // (given back: handed over now in the same order, though no frame is drawn after it)
        if (fewer) MBView.glyphsOnly();
    }

    /** The glyph drawn last, not put in the atlas, let go. */
    static void dropHeld() {
        if (held != null) held.recycle();
        held = null;
        heldBytes = null;
        heldKey = -1;
    }

    /**
     * `e` drawn in white a pixel round its bounds, at `sc` pixels a point with `p` (its font at that size), its ink
     * moved right by `subDx` pixels (its phase) and the bitmap's edges on whole pixels round it so moved, a pixel of
     * room on both sides: on any thread, with that thread's scratch.
     */
    static Drawn draw(Entry e, float sc, float subDx, Paint p, int faces, int slotGen, Scratch scratch) {
        Drawn d = new Drawn();
        d.scale = sc;
        d.faces = faces;
        GlyphBounds bounds = e.bounds;
        if (bounds == null || bounds.scale != sc || bounds.faces != faces || bounds.slotGen != slotGen) {
            bounds = new GlyphBounds(e, sc, faces, slotGen, p);
            e.bounds = bounds;
        }
        Rect b = bounds.rect;
        int pad = 1;
        if (b.width() <= 0 || b.height() <= 0) return d;
        int x0 = (int) Math.floor(b.left + subDx) - pad, x1 = (int) Math.ceil(b.right + subDx) + pad;
        int pw = x1 - x0, ph = b.height() + 2 * pad;
        if (pw > 512 || ph > 512) return d;
        d.x0 = x0;
        d.y0 = b.top - pad;
        float x = -x0 + subDx, y = pad - b.top;
        if (!e.mayColour && !scratch.lastOutlined && drawAlpha(d, e.text, x, y, p, pw, ph, scratch)) return d;

        // The setting can change between draws. Check the actual ARGB pixels even after an alpha retry.
        if (pw <= Scratch.COLOR_SIZE && ph <= Scratch.COLOR_SIZE) {
            if (scratch.colorBmp == null) scratch.initColor();
            scratch.colorCanvas.drawRect(0, 0, pw, ph, scratch.clearPaint);
            scratch.colorCanvas.drawText(e.text, x, y, p);
            trimArgb(d, scratch.colorBmp, pw, ph, scratch, e);
        } else {
            Bitmap bmp = Bitmap.createBitmap(pw, ph, Bitmap.Config.ARGB_8888);
            try {
                drawLarge(scratch.canvas, bmp, e.text, x, y, p);
                trimArgb(d, bmp, pw, ph, scratch, e);
            } finally {
                if (d.bmp != bmp) bmp.recycle();
            }
        }
        return d;
    }

    private static void drawLarge(Canvas canvas, Bitmap bmp, String text, float x, float y, Paint p) {
        canvas.setBitmap(bmp);
        try {
            canvas.drawText(text, x, y, p);
        } finally {
            canvas.setBitmap(null);
        }
    }

    /** False if the alpha mask may include a black outline and needs a second draw in colour. */
    private static boolean drawAlpha(Drawn d, String text, float x, float y, Paint p, int pw, int ph, Scratch scratch) {
        ByteBuffer pixels;
        int stride;
        if (pw <= Scratch.SMALL_W && ph <= Scratch.SMALL_H) {
            if (scratch.smallAlphaBmp == null) scratch.initSmallAlpha();
            scratch.smallAlphaCanvas.drawRect(0, 0, pw, ph, scratch.clearPaint);
            scratch.smallAlphaCanvas.drawText(text, x, y, p);
            pixels = scratch.smallAlphaBuf;
            stride = scratch.smallAlphaStride;
            pixels.clear();
            scratch.smallAlphaBmp.copyPixelsToBuffer(pixels);
        } else if (pw <= Scratch.ALPHA_SIZE && ph <= Scratch.ALPHA_SIZE) {
            if (scratch.alphaBmp == null) scratch.initAlpha();
            scratch.alphaCanvas.drawRect(0, 0, pw, ph, scratch.clearPaint);
            scratch.alphaCanvas.drawText(text, x, y, p);
            pixels = scratch.alphaBuf;
            stride = scratch.alphaStride;
            pixels.clear();
            scratch.alphaBmp.copyPixelsToBuffer(pixels);
        } else {
            Bitmap bmp = Bitmap.createBitmap(pw, ph, Bitmap.Config.ALPHA_8);
            try {
                drawLarge(scratch.canvas, bmp, text, x, y, p);
                stride = bmp.getRowBytes();
                if (scratch.largeAlphaBuf == null || scratch.largeAlphaBuf.capacity() < stride * ph) {
                    scratch.largeAlphaBuf = ByteBuffer.allocate(stride * ph);
                }
                pixels = scratch.largeAlphaBuf;
                pixels.clear();
                bmp.copyPixelsToBuffer(pixels);
            } finally {
                bmp.recycle();
            }
        }
        if (HighTextContrast.mayBeOutlined(pixels.array(), stride, pw, ph)) return false;
        int[] m = scratch.trimMetrics;
        d.bytes = GlyphTrim.trimAlphaFromStrided(pixels.array(), stride, pw, ph, m);
        d.w = m[0];
        d.h = m[1];
        d.x0 += m[2];
        d.y0 += m[3];
        return true;
    }

    private static void trimArgb(Drawn d, Bitmap bmp, int pw, int ph, Scratch scratch, Entry e) {
        int[] m = scratch.trimMetrics;
        boolean plain = !e.mayColour;
        if (scratch.px.length < pw * ph) scratch.px = new int[Math.max(pw * ph, scratch.px.length * 2)];
        bmp.getPixels(scratch.px, 0, pw, 0, 0, pw, ph);
        boolean outlined = (plain || !HighTextContrast.emojiWithMore(e.text))
                && HighTextContrast.removeOutline(scratch.px, pw, ph, plain);
        if (plain) scratch.lastOutlined = outlined;
        d.bytes = GlyphTrim.inspectAndTrimArgb(scratch.px, pw, ph, m);
        d.color = m[0];
        d.w = m[1];
        d.h = m[2];
        int left = m[3], top = m[4], iw = m[5], ih = m[6];
        if (d.w != 0 && GlyphTrim.fits(iw, ih)) {
            d.x0 += left - 1;
            d.y0 += top - 1;
        }
        GlyphTrim.ArgbOutput output = GlyphTrim.argbOutput(m, pw, ph, bmp == scratch.colorBmp);
        if (output == GlyphTrim.ArgbOutput.NONE) return;
        if (output == GlyphTrim.ArgbOutput.KEEP) {
            d.bmp = bmp;
            return;
        }

        // Copy the original premultiplied pixels, avoiding a round trip through straight ARGB.
        Bitmap copy = Bitmap.createBitmap(d.w, d.h, Bitmap.Config.ARGB_8888);
        scratch.trimSrc.set(left, top, left + iw, top + ih);
        scratch.trimDst.set(1, 1, 1 + iw, 1 + ih);
        Canvas c = scratch.canvas;
        try {
            c.setBitmap(copy);
            c.drawBitmap(bmp, scratch.trimSrc, scratch.trimDst, null);
            d.bmp = copy;
        } finally {
            c.setBitmap(null);
            if (d.bmp == null) copy.recycle();
        }
    }

    /**
     * Whether a cluster may be drawn in colours of its own (an emoji's): false only where every unit of it is of what
     * no font draws so (letters of Latin, Greek and Cyrillic and their marks, ASCII's, Han, kana, Hangul, the full
     * width's punctuation, and common monochrome punctuation, arrows ←↑→↓, math − ∞ ≈ ≠ ≤ ≥, box drawing and the check
     * and cross ✓ ✗); a unit of anything else (a symbol, a pair of surrogates, U+FE0F, U+200D, U+20E3, © and ®, ↔,
     * 〰 and 〽) says it may.
     */
    static boolean mayBeColour(String s) {
        for (int i = 0, n = s.length(); i < n; i++) {
            char c = s.charAt(i);
            boolean plain = (c >= 0x20 && c <= 0x7E)
                || (c >= 0xA0 && c <= 0x24F && c != 0xA9 && c != 0xAE)
                || (c >= 0x300 && c <= 0x4FF)
                || (c >= 0x2010 && c <= 0x2027)
                || (c >= 0x2030 && c <= 0x2033)
                || c == 0x20AC
                || c == 0x2103
                || (c >= 0x2190 && c <= 0x2193)
                || c == 0x2212 || c == 0x221E || c == 0x2248
                || c == 0x2260 || c == 0x2264 || c == 0x2265
                || (c >= 0x2500 && c <= 0x257F)
                || c == 0x2713 || c == 0x2717
                || (c >= 0x3000 && c <= 0x30FF && c != 0x3030 && c != 0x303D)
                || (c >= 0x3400 && c <= 0x4DBF)
                || (c >= 0x4E00 && c <= 0x9FFF)
                || (c >= 0xAC00 && c <= 0xD7A3)
                || (c >= 0xFF01 && c <= 0xFF5E);
            if (!plain) return true;
        }
        return false;
    }

    /**
     * The glyphs put since the last frame was drawn, into their atlases before this one is: those put one after
     * another on a shelf of one in one upload (side by side, a pixel apart, right of what the shelf had), not one each;
     * one put anywhere else (another shelf, another plot, the other atlas) starts another. The words' atlas takes a
     * glyph's cover alone (drawn in white: its alpha), a byte a texel. The texture bound on the unit active, as it was
     * bound for each glyph before.
     */
    static boolean flush(boolean presenting) {
        return MBView.uploadedInline(upload(placed), presenting);
    }

    /** Consume the list in order on the GL thread. True if a storage failure invalidated either atlas. */
    static boolean upload(ArrayList<Placed> placed) {
        int n = placed.size();
        if (n == 0) return false;
        // (how many pages each atlas has and its active page side: a glyph on a page past them or out of bounds is not put)
        int[] have = {Native.atlasPagesHave(false), Native.atlasPagesHave(true)};
        int s0 = Native.atlasSide(false), s1 = Native.atlasSide(true);
        boolean[] lost = {false, false};
        int[] sides = {s0 > 0 ? s0 : ATLAS_SIDE, s1 > 0 ? s1 : COLOUR_ATLAS_SIDE};
        // Reserve every row and page before overwriting any texels. A late growth failure can require
        // replaying the previous frame, whose glyphs may still occupy the very same slots.
        int i = 0;
        while (i < n) {
            Placed first = placed.get(i);
            int ci = first.colour ? 1 : 0;
            if (first.pages > 0) {
                int previous = have[ci];
                if (!Native.atlasPages(first.colour, first.pages)) lost[ci] = true;
                have[ci] = Native.atlasPagesHave(first.colour);
                sides[ci] = Native.atlasSide(first.colour);
                if (have[ci] < previous) {
                    // A page returned here may be allocated again later in this same batch.
                    for (int k = 0; k < i; k++) {
                        Placed g = placed.get(k);
                        if (g.colour == first.colour && g.y >= have[ci] * sides[ci]) g.rowEnd = 0;
                    }
                }
                i++;
                continue;
            }
            // After a failed allocation the rest of this channel still uses the old page stride.
            // Keep processing page operations, but only the next layout can supply valid glyphs.
            if (lost[ci]) {
                i++;
                continue;
            }
            int side = sides[ci];
            int page = side > 0 && first.y >= 0 ? first.y / side : -1;
            int ly = page >= 0 ? first.y - page * side : -1;
            if (page < 0 || page >= have[ci] || first.x < 0 || first.x + first.w > side || ly < 0 || ly + first.h > side) {
                i++;
                continue;
            }
            int j = i, right = first.x - 1, h = 0;
            while (j < n && placed.get(j).pages == 0 && placed.get(j).colour == first.colour
                    && placed.get(j).y == first.y && placed.get(j).x == right + 1
                    && placed.get(j).x + placed.get(j).w <= side && ly + placed.get(j).h <= side) {
                Placed g = placed.get(j);
                right = g.x + g.w;
                h = Math.max(h, g.h);
                j++;
            }
            if (Native.atlasPrepareUpload(first.colour, first.x, first.y, right - first.x, h)) {
                first.rowEnd = j;
                first.rowHeight = h;
            } else {
                lost[ci] = true;
            }
            i = j;
        }

        boolean failed = lost[0] || lost[1];
        boolean hold = failed && !MBView.allowPartialAtlas();
        int bound = -1;
        i = 0;
        while (i < n) {
            Placed first = placed.get(i);
            int ci = first.colour ? 1 : 0;
            if (hold || lost[ci] || first.rowEnd == 0) {
                first.release();
                i++;
                continue;
            }
            int j = first.rowEnd, h = first.rowHeight;
            Placed last = placed.get(j - 1);
            int w = last.x + last.w - first.x;
            int page = first.y / sides[ci], ly = first.y % sides[ci];
            int tex = first.colour ? Native.colourAtlasTexture() : Native.atlasTexture();
            if (tex != bound) {
                GLES30.glBindTexture(GLES30.GL_TEXTURE_2D_ARRAY, tex);
                bound = tex;
            }
            if (first.colour) {
                if (j - i == 1) {
                    colourPut(first.x, ly, page, first.bmp);
                } else {
                    Bitmap row = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888);
                    Canvas c = new Canvas(row);
                    for (int k = i; k < j; k++) {
                        Placed g = placed.get(k);
                        c.drawBitmap(g.bmp, g.x - first.x, 0, null);
                    }
                    colourPut(first.x, ly, page, row);
                    row.recycle();
                }
            } else {
                GLES30.glPixelStorei(GLES30.GL_UNPACK_ALIGNMENT, 1);
                if (j - i == 1 && first.bytes != null) {
                    ByteBuffer one = glyphBuffer(first.bytes.length);
                    one.put(first.bytes);
                    one.flip();
                    GLES30.glTexSubImage3D(GLES30.GL_TEXTURE_2D_ARRAY, 0, first.x, ly, page, first.w, first.h, 1,
                            GLES30.GL_RED, GLES30.GL_UNSIGNED_BYTE, one);
                } else if (j - i == 1 && first.bmp.getConfig() == Bitmap.Config.ALPHA_8
                        && first.bmp.getRowBytes() == first.w) {
                    // one glyph drawn as its cover alone: its bytes as they are
                    ByteBuffer one = coverOf(first.bmp);
                    GLES30.glTexSubImage3D(GLES30.GL_TEXTURE_2D_ARRAY, 0, first.x, ly, page, first.w, first.h, 1,
                            GLES30.GL_RED, GLES30.GL_UNSIGNED_BYTE, one);
                } else {
                    // each glyph's alpha where it lies in the row, nothing (0) round it
                    if (cover == null || cover.capacity() < w * h) {
                        cover = ByteBuffer.allocateDirect(Math.max(w * h, 1 << 16)).order(ByteOrder.nativeOrder());
                    }
                    cover.clear();
                    for (int b = 0; b < w * h; b += ZEROS.length) {
                        cover.position(b);
                        cover.put(ZEROS, 0, Math.min(ZEROS.length, w * h - b));
                    }
                    for (int k = i; k < j; k++) {
                        Placed g = placed.get(k);
                        int gw = g.w, gh = g.h;
                        int ox = g.x - first.x;
                        if (g.bytes != null) {
                            for (int y = 0; y < gh; y++) {
                                cover.position(y * w + ox);
                                cover.put(g.bytes, y * gw, gw);
                            }
                        } else if (g.bmp.getConfig() == Bitmap.Config.ALPHA_8) {
                            // (its rows as Android keeps them, each maybe longer than the glyph is wide)
                            ByteBuffer src = coverOf(g.bmp);
                            int rb = g.bmp.getRowBytes();
                            for (int y = 0; y < gh; y++) {
                                src.limit(y * rb + gw);
                                src.position(y * rb);
                                cover.position(y * w + ox);
                                cover.put(src);
                            }
                        } else {
                            if (px.length < gw * gh) px = new int[gw * gh * 2];
                            g.bmp.getPixels(px, 0, gw, 0, 0, gw, gh);
                            for (int y = 0; y < gh; y++)
                                for (int x = 0; x < gw; x++) cover.put(y * w + ox + x, (byte) (px[y * gw + x] >>> 24));
                        }
                    }
                    cover.position(0);
                    GLES30.glTexSubImage3D(GLES30.GL_TEXTURE_2D_ARRAY, 0, first.x, ly, page, w, h, 1, GLES30.GL_RED,
                            GLES30.GL_UNSIGNED_BYTE, cover);
                }
                GLES30.glPixelStorei(GLES30.GL_UNPACK_ALIGNMENT, 4);
            }
            for (int k = i; k < j; k++) placed.get(k).release();
            i = j;
        }
        placed.clear();
        return failed;
    }

    /**
     * Colour glyphs' pixels ({@code bmp}, ARGB_8888: premultiplied, RGBA in memory, as GLUtils.texSubImage2D gave
     * them) into page {@code page} of their atlas, their top left at x, y on it.
     */
    static void colourPut(int x, int y, int page, Bitmap bmp) {
        int bw = bmp.getWidth(), bh = bmp.getHeight();
        Bitmap b = bmp.getConfig() == Bitmap.Config.ARGB_8888 && bmp.getRowBytes() == bw * 4
                ? bmp : bmp.copy(Bitmap.Config.ARGB_8888, false);
        ByteBuffer px = glyphBuffer(bw * bh * 4);
        b.copyPixelsToBuffer(px);
        px.flip();
        GLES30.glPixelStorei(GLES30.GL_UNPACK_ALIGNMENT, 4);
        GLES30.glTexSubImage3D(GLES30.GL_TEXTURE_2D_ARRAY, 0, x, y, page, bw, bh, 1, GLES30.GL_RGBA,
                GLES30.GL_UNSIGNED_BYTE, px);
        if (b != bmp) b.recycle();
    }

    /**
     * A glyph's pixels as they are read (flush), its bytes where it was drawn as its cover alone, and a row's cover as
     * it is uploaded: kept from one to the next.
     */
    static int[] px = new int[4096];
    static ByteBuffer glyphBytes;
    static ByteBuffer cover;
    static final byte[] ZEROS = new byte[4096];

    /** The cleared upload buffer for one glyph. */
    static ByteBuffer glyphBuffer(int n) {
        if (glyphBytes == null || glyphBytes.capacity() < n) {
            glyphBytes = ByteBuffer.allocateDirect(Math.max(n, 1 << 16)).order(ByteOrder.nativeOrder());
        }
        glyphBytes.clear();
        return glyphBytes;
    }

    /** The bytes of `bmp` (ALPHA_8: a byte a pixel, a row getRowBytes long) in glyphBytes, from its start. */
    static ByteBuffer coverOf(Bitmap bmp) {
        ByteBuffer bytes = glyphBuffer(bmp.getRowBytes() * bmp.getHeight());
        bmp.copyPixelsToBuffer(bytes);
        bytes.flip();
        return bytes;
    }

    /** What was put and not uploaded, let go: the atlas is gone (reset). */
    static void dropPlaced() {
        for (Placed g : placed) g.release();
        placed.clear();
    }

    // ---- drawing ahead: the glyphs shaped and not drawn yet (text.mbt glyphs_ahead), on a dedicated thread ----
    // A phase at a time: each glyph asked by a frame at the phase its key says (bits 26..27: where its line put it,
    // text.mbt laid_ahead; phase 0 for one shaped and not laid out), in askedFirst. Extra phases are queued into
    // askedRest (breadth-first across glyphs) only once a glyph is actually requested at a second distinct phase
    // (sub-pixel horizontal motion), so static and whole-pixel-moving text never rasterizes 3x unused phases. A phase
    // the app's thread asks for is taken if ready, else drawn immediately on the app's thread without blocking on a
    // lower-priority worker thread.

    /** The most glyphs asked for or drawn ahead and not placed yet (the oldest drawn let go past it). */
    static final int AHEAD_MOST = GlyphsAhead.AHEAD_MOST;
    // (a glyph asked ahead in a face tried out that changed since: dropped, its slot's generation moved on)
    static final GlyphsAhead<Entry, Drawn> ahead = new GlyphsAhead<>(Drawn::release, AHEAD_MOST, e -> slotGen(e.style));
    // The app thread starts the worker on the first request.
    static Thread[] aheadThreads;

    /** Extra workers contend for Skia's global FreeType lock even on many-core devices. */
    static int aheadThreadCount() {
        return GlyphsAhead.WORKER_COUNT;
    }

    /**
     * The glyphs of keys[0..n) (each with the phase to draw first: glyphSub) to draw ahead at that phase (and the
     * remaining phases only if the glyph was already seen at another phase), at the scale and in the faces of now.
     * The app's thread.
     */
    static void ahead(int[] ks, int n) {
        if (ahead.ahead(entries, ks, n, density(), faces, generation)) startAhead();
    }

    /** Pauses background glyph rasterization for the duration of a foreground frame (app thread). */
    static void beginFrame() {
        ahead.beginFrame();
    }

    /** Ends the foreground frame gate and wakes background rasterization once the frame is handed over (app thread). */
    static void endFrame() {
        if (ahead.endFrame()) startAhead();
    }

    /**
     * Ends active foreground paint, flushes deferred extra-phase requests for moved glyphs in a single lock
     * acquisition, and resumes paused background work (app thread; idempotent O(1) no-op on steady frames).
     */
    static void flushAhead() {
        if (!aheadPaintActive) return;
        aheadPaintActive = false;
        boolean wake = ahead.flushPending(fgPending, density(), faces, generation);
        fgPending.clear();
        if (wake) startAhead();
    }

    static void startAhead() {
        if (aheadThreads != null) return;
        aheadThreads = new Thread[aheadThreadCount()];
        for (int i = 0; i < aheadThreads.length; i++) {
            Thread t = new Thread(MBText::drawAhead, "invar glyphs " + i);
            t.setDaemon(true);
            t.start();
            aheadThreads[i] = t;
        }
    }

    /**
     * A thread ahead: a phase of a glyph at a time taken, every first phase asked before any other, and drawn with its
     * own paints and scratch, as the app's thread would draw it.
     */
    static void drawAhead() {
        // Nice 0 keeps the worker in top-app, below the logic and GL threads. It lets the first
        // batch compete with other normal-priority work between layout and paint.
        android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_DEFAULT);
        HashMap<Long, Paint> paints = new HashMap<>();
        int paintsFaces = -1;
        // (the generation of each face slot the paints were made in: a face tried out changed, its paints made anew)
        int[] paintsSlotGen = new int[FACES];
        Scratch scratch = new Scratch();
        while (true) {
            GlyphsAhead.Claim<Entry> c;
            synchronized (ahead.lock) {
                while ((c = ahead.claimNext()) == null) {
                    try {
                        ahead.lock.wait();
                    } catch (InterruptedException x) {
                        return;
                    }
                }
            }
            Entry e = c.slot;
            int s = Integer.numberOfTrailingZeros(c.bit);
            Drawn d = null;
            try {
                int slot = TextFaces.slotOf(e.style);
                if (c.faces != paintsFaces) {
                    paints.clear();
                    Arrays.fill(paintsSlotGen, -1);
                    paintsFaces = c.faces;
                    paintsSlotGen[slot] = c.slotGen;
                } else if (c.slotGen != paintsSlotGen[slot]) {
                    // (a face tried out changed: its own paints made anew, every other face's kept)
                    final int changed = slot;
                    paints.keySet().removeIf(k -> TextFaces.fontKeySlot(k) == changed);
                    paintsSlotGen[slot] = c.slotGen;
                }
                d = draw(e, c.scale, subDx(s), paintIn(paints, e.size * c.scale, e.weight, e.style), c.faces, c.slotGen,
                        scratch);
            } catch (Throwable x) {
                // (out of memory for its picture, as much as anything: let be, drawn on the app's thread when it is asked
                // for; never left drawing for that thread to wait on)
                Host.log("glyph ahead: " + x);
            }
            ahead.finish(c, d);
        }
    }

    // ---- the platform's own text drawing (textref_native.mbt, for src/textdiff) ----
    // A line drawn as an app's text is (StaticLayout, as Compose's Text and TextView draw it, with the default font
    // features) into a bitmap at the places Invar draws it; and the window's own picture, read back from GL right after
    // the next frame is drawn. PNGs in the app's files/textdiff.

    static Bitmap refBitmap;
    static Canvas refCanvas;
    static float refScale;
    static String frameName;

    static File refFile(String name) {
        File d = new File(Host.activity.getFilesDir(), "textdiff");
        d.mkdirs();
        return new File(d, name + ".png");
    }

    static boolean save(Bitmap b, String name) {
        try (FileOutputStream o = new FileOutputStream(refFile(name))) {
            return b.compress(Bitmap.CompressFormat.PNG, 100, o);
        } catch (Exception e) {
            Host.log("textdiff: " + name + ": " + e);
            return false;
        }
    }

    static void refBegin(double w, double h, double scale, int bg) {
        refScale = (float) scale;
        refBitmap = Bitmap.createBitmap((int) Math.round(w * scale), (int) Math.round(h * scale), Bitmap.Config.ARGB_8888);
        refCanvas = new Canvas(refBitmap);
        refCanvas.drawColor(0xFF000000 | bg);
    }

    static void refText(String text, double size, int weight, int style, double x, double base, int color, double[] out) {
        for (int i = 0; i < 5; i++) out[i] = 0;
        if (refCanvas == null) return;
        float d = refScale;
        TextPaint p = new TextPaint(Paint.ANTI_ALIAS_FLAG);
        p.setTypeface(typeface(style, weight));
        p.setTextSize((float) size * d);
        p.setColor(0xFF000000 | color);
        StaticLayout l = StaticLayout.Builder.obtain(text, 0, text.length(), p, 1 << 20)
                .setIncludePad(false).setAlignment(Layout.Alignment.ALIGN_NORMAL).build();
        // the line's left edge at x (a right-to-left paragraph is laid out against the right of its width)
        float left = l.getLineLeft(0);
        refCanvas.save();
        refCanvas.translate((float) x * d - left, (float) base * d - l.getLineBaseline(0));
        l.draw(refCanvas);
        refCanvas.restore();
        out[0] = l.getLineWidth(0) / d;
        Rect b = new Rect();
        p.getTextBounds(text, 0, text.length(), b);
        out[1] = b.left / d;
        out[2] = b.top / d;
        out[3] = b.right / d;
        out[4] = b.bottom / d;
    }

    static boolean refEnd(String name) {
        if (refBitmap == null) return false;
        boolean ok = save(refBitmap, name);
        refBitmap.recycle();
        refBitmap = null;
        refCanvas = null;
        return ok;
    }

    static boolean refFrame(String name) {
        frameName = name;
        return true;
    }

    /** Whether a picture is asked of the frame being made (refFrame): it is drawn then, whatever it shows. */
    static boolean frameAsked() {
        return frameName != null;
    }

    /** The picture asked of the frame being made (refFrame), taken with it as it is handed over (the app's thread). */
    static String takeFrameName() {
        String name = frameName;
        frameName = null;
        return name;
    }

    /** After each frame is drawn, with both on the GL thread: the picture asked for (refFrame), before it is shown. */
    static void frameDrawn() {
        String name = takeFrameName();
        if (name != null) frameDrawn(name);
    }

    /** After a frame is drawn, on the GL thread: the picture of it asked for (refFrame), before it is shown. */
    static void frameDrawn(String name) {
        int w = Host.view.getWidth(), h = Host.view.getHeight();
        ByteBuffer buf = ByteBuffer.allocateDirect(w * h * 4).order(ByteOrder.nativeOrder());
        GLES30.glReadPixels(0, 0, w, h, GLES30.GL_RGBA, GLES30.GL_UNSIGNED_BYTE, buf);
        Bitmap up = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888);
        up.copyPixelsFromBuffer(buf);
        // GL's rows go up from the bottom
        android.graphics.Matrix m = new android.graphics.Matrix();
        m.preScale(1, -1);
        Bitmap b = Bitmap.createBitmap(up, 0, 0, w, h, m, false);
        save(b, name);
        up.recycle();
        b.recycle();
    }
}
