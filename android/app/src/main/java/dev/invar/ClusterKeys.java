package dev.invar;

import java.util.concurrent.ConcurrentHashMap;

/**
 * A font's clusters and their glyph keys (in a {@link KeyTable}), found with no lock by every thread that shapes (the
 * app's, and those shaping off it: MBText.shapeDetached) and added to under the table's lock: by the cluster, and a
 * cluster of one UTF-16 unit by that unit too, a page of 256 at a time holding key + 1 (0: none yet; a page read on
 * another thread before it was filled reads none, never a wrong key), its key found with no string made and none
 * hashed. Made in a table's epoch: one whose table was cleared since adds nothing ({@link #STALE}).
 * Zero Android dependencies: run directly under the pure-JDK tests.
 */
final class ClusterKeys {
    /** A cluster asked of a font made before its table was cleared: the shape it is in is of no table now. */
    static final int STALE = -3;

    interface Make<E> {
        E make(String cluster, float size, int weight, int style);
    }

    static class Font {
        final int epoch;
        final ConcurrentHashMap<String, Integer> map = new ConcurrentHashMap<>();
        final int[][] units = new int[256][];

        Font(int epoch) {
            this.epoch = epoch;
        }
    }

    private ClusterKeys() {}

    /** The key of `cluster` in `font`: found with no lock, else added under the table's lock (-1: the table is full). */
    static <E> int intern(KeyTable<E> table, Font font, String cluster, float size, int weight, int style, Make<E> make) {
        Integer id = font.map.get(cluster);
        if (id != null) return id;
        synchronized (table.lock) {
            if (font.epoch != table.epoch()) return STALE;
            id = font.map.get(cluster);
            if (id != null) return id;
            int k = table.append(make.make(cluster, size, weight, style));
            if (k >= 0) font.map.put(cluster, k);
            return k;
        }
    }

    /** The key of the cluster of the one unit `c` in `font`: from its page once it has one (as intern gives it). */
    static <E> int unitKey(KeyTable<E> table, Font font, char c, float size, int weight, int style, Make<E> make) {
        int[] page = font.units[c >>> 8];
        if (page != null) {
            int v = page[c & 255];
            if (v != 0) return v - 1;
        }
        synchronized (table.lock) {
            if (font.epoch != table.epoch()) return STALE;
            String s = String.valueOf(c);
            Integer id = font.map.get(s);
            int k;
            if (id != null) {
                k = id;
            } else {
                k = table.append(make.make(s, size, weight, style));
                if (k < 0) return k;
                font.map.put(s, k);
            }
            page = font.units[c >>> 8];
            if (page == null) {
                page = new int[256];
                font.units[c >>> 8] = page;
            }
            page[c & 255] = k + 1;
            return k;
        }
    }
}
