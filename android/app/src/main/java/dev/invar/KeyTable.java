package dev.invar;

import java.util.AbstractList;

/**
 * The glyph keys' table (MBText's entries: a key is its index), read with no lock on any thread and added to only
 * under {@link #lock}: by the app's thread shaping and by the threads that shape off it (MBText.shapeDetached).
 * Pages of {@link #PAGE} entries, each made once and never moved, so a reader holding a key added on another thread
 * finds its entry without a copy of the table racing it; what is past the count a reader has seen is looked for again
 * under the lock (a key handed over by a racy read of a cluster's page). Cleared (the keys forgotten) only under the
 * lock, its {@link #epoch} moved on, so a shaper that began before learns its keys are of no table now.
 * Zero Android dependencies: run directly under the pure-JDK tests.
 */
final class KeyTable<E> extends AbstractList<E> {
    static final int PAGE_BITS = 10;
    static final int PAGE = 1 << PAGE_BITS;
    static final int PAGES = 256;
    static final int MOST = PAGE * PAGES;

    final Object lock;
    private volatile Object[][] pages = new Object[PAGES][];
    private volatile int count;
    private volatile int epoch;

    KeyTable(Object lock) {
        this.lock = lock;
    }

    @Override
    public int size() {
        return count;
    }

    /** The entry of key `i`, or null (none, or of a table cleared since). No lock unless the key is past the count. */
    @Override
    @SuppressWarnings("unchecked")
    public E get(int i) {
        if (i < 0 || i >= MOST) return null;
        if (i >= count) {
            synchronized (lock) {
                return at(i);
            }
        }
        return at(i);
    }

    @SuppressWarnings("unchecked")
    private E at(int i) {
        Object[][] ps = pages;
        if (i >= count) return null;
        Object[] p = ps[i >>> PAGE_BITS];
        return p == null ? null : (E) p[i & (PAGE - 1)];
    }

    /** The table's epoch: moves on as it is cleared. */
    int epoch() {
        return epoch;
    }

    /** Appends `e` under the lock: its key, or -1 where the table is full (drawn as nothing till the keys are swept). */
    int append(E e) {
        int n = count;
        if (n >= MOST) return -1;
        Object[][] ps = pages;
        Object[] p = ps[n >>> PAGE_BITS];
        if (p == null) {
            p = new Object[PAGE];
            ps[n >>> PAGE_BITS] = p;
        }
        p[n & (PAGE - 1)] = e;
        // (published by the count's volatile write: whoever reads the new count reads the entry)
        count = n + 1;
        return n;
    }

    /**
     * Forgets every key, under the lock: the epoch moved on, then a new table of pages (readers of the old one see what
     * they saw). The epoch first: a reader with no lock that reads the new count or the new pages (volatile, after the
     * epoch's volatile write in the one order of them) reads the new epoch as it looks after, so a key of the epoch
     * before found missing or another's is never taken for one of the epoch it reads; the epoch moved on last, a reader
     * could find the new empty pages with the old count and still read the old epoch.
     */
    @Override
    public void clear() {
        epoch = epoch + 1;
        count = 0;
        pages = new Object[PAGES][];
    }
}
