package dev.invar;

import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicLong;
import java.util.concurrent.atomic.AtomicReference;

/**
 * Pure-JDK tests for {@link KeyTable} and {@link ClusterKeys}: the glyph keys MBText's app thread and the threads
 * shaping off it (MBText.shapeDetached) share. Several threads shaping the same words at once, while the app's thread
 * shapes them too and forgets every key now and then (keysSweep), give each cluster one key in a table's epoch, the
 * same on every thread, its entry that cluster's; a key asked of a font of a table cleared since says STALE, never a
 * key of the new table. Run via {@code scripts/check-android-host.sh}.
 */
public final class ClusterKeysTest {
    private static int failed;

    private static void check(boolean ok, String what) {
        if (ok) return;
        failed++;
        StackTraceElement at = new Throwable().getStackTrace()[1];
        System.err.println("ClusterKeysTest.java:" + at.getLineNumber() + ": failed: " + what);
    }

    static final class E {
        final String text;
        final float size;
        final int weight, style;

        E(String text, float size, int weight, int style) {
            this.text = text;
            this.size = size;
            this.weight = weight;
            this.style = style;
        }
    }

    static final ClusterKeys.Make<E> MAKE = E::new;

    /** The words every thread shapes: Latin, Han, kana, Hangul, and clusters of more than one unit. */
    static final String[] WORDS = {
        "the quick brown fox", "滚入历史消息时直接命中", "ひらがなカタカナ", "한국어 문장", "éà", "😀👍",
        "👨‍👩‍👧", "0123456789", "ÀÉÎÕÜ àéîõü",
    };

    /** The clusters of `s` as a shaper cuts them here: a unit at a time, a surrogate pair or a unit and its marks whole. */
    static List<String> clusters(String s) {
        List<String> out = new ArrayList<>();
        int i = 0;
        while (i < s.length()) {
            int j = i + 1;
            if (Character.isHighSurrogate(s.charAt(i)) && j < s.length()) j++;
            while (j < s.length() && (s.charAt(j) == '‍' || Character.getType(s.charAt(j)) == Character.NON_SPACING_MARK
                    || (s.charAt(j - 1) == '‍'))) {
                if (Character.isHighSurrogate(s.charAt(j)) && j + 1 < s.length()) j++;
                j++;
            }
            out.add(s.substring(i, j));
            i = j;
        }
        return out;
    }

    /** Shapes `s` in `font` as MBText.shapeIn keys it: a unit's by its page, others interned. */
    static int[] shape(KeyTable<E> t, ClusterKeys.Font font, String s) {
        List<String> cs = clusters(s);
        int[] keys = new int[cs.size()];
        for (int i = 0; i < cs.size(); i++) {
            String c = cs.get(i);
            keys[i] = c.length() == 1 ? ClusterKeys.unitKey(t, font, c.charAt(0), 15f, 400, 0, MAKE)
                    : ClusterKeys.intern(t, font, c, 15f, 400, 0, MAKE);
        }
        return keys;
    }

    /** One thread: keys as asked, each of its cluster's entry. */
    static void single() {
        Object lock = new Object();
        KeyTable<E> t = new KeyTable<>(lock);
        ClusterKeys.Font f = new ClusterKeys.Font(t.epoch());
        int[] a = shape(t, f, "abca");
        check(a[0] == 0 && a[1] == 1 && a[2] == 2 && a[3] == 0, "keys in order, the same letter the same key");
        check(t.size() == 3 && t.get(1).text.equals("b"), "the table holds each cluster once");
        int[] e = shape(t, f, "😀a");
        check(e[0] == 3 && e[1] == 0 && t.get(3).text.equals("😀"), "a pair interned, a unit by its page");
        check(t.get(99) == null && t.get(-1) == null && t.get(KeyTable.MOST) == null, "no entry past the table");
        synchronized (lock) {
            t.clear();
        }
        check(t.size() == 0 && t.get(0) == null, "cleared: no key");
        check(ClusterKeys.unitKey(t, f, 'z', 15f, 400, 0, MAKE) == ClusterKeys.STALE, "a font of before the clear: STALE");
        check(ClusterKeys.intern(t, f, "zz", 15f, 400, 0, MAKE) == ClusterKeys.STALE, "interned in it: STALE");
        check(ClusterKeys.unitKey(t, f, 'a', 15f, 400, 0, MAKE) == 0,
                "(a key found on a stale font's page with no lock is the old one: shapeDetached drops it by the generation)");
        ClusterKeys.Font g = new ClusterKeys.Font(t.epoch());
        check(shape(t, g, "q")[0] == 0 && t.get(0).text.equals("q"), "a font of the new epoch: keys from 0 again");
    }

    /** A table full: -1 (drawn as nothing), never an exception. */
    static void full() {
        Object lock = new Object();
        KeyTable<E> t = new KeyTable<>(lock);
        ClusterKeys.Font f = new ClusterKeys.Font(t.epoch());
        int k = 0;
        for (int i = 0; i < KeyTable.MOST; i++) k = ClusterKeys.intern(t, f, "c" + i, 15f, 400, 0, MAKE);
        check(k == KeyTable.MOST - 1 && t.size() == KeyTable.MOST, "the table filled to its last page");
        check(ClusterKeys.intern(t, f, "one more", 15f, 400, 0, MAKE) == -1, "past it: -1");
        check(ClusterKeys.unitKey(t, f, '一', 15f, 400, 0, MAKE) == -1, "a unit past it: -1");
    }

    /**
     * Threads shaping the same words in the same fonts at once, the app's among them, with sweeps: in each epoch every
     * thread's keys for a word are the same and each key's entry is its cluster; no exception, no torn entry.
     */
    static void concurrent() throws Exception {
        final int threads = 8, rounds = 400, sweeps = 25;
        Object lock = new Object();
        KeyTable<E> t = new KeyTable<>(lock);
        // (the fonts of now, made anew as the keys are swept: MBText.keys)
        AtomicReference<ClusterKeys.Font[]> fonts = new AtomicReference<>(newFonts(t));
        AtomicInteger errors = new AtomicInteger();
        AtomicInteger stale = new AtomicInteger();
        AtomicInteger checked = new AtomicInteger();
        AtomicBoolean done = new AtomicBoolean();
        CountDownLatch start = new CountDownLatch(1);
        List<Thread> ts = new ArrayList<>();
        for (int n = 0; n < threads; n++) {
            final int me = n;
            Thread th = new Thread(() -> {
                try {
                    start.await();
                    for (int r = 0; r < rounds; r++) {
                        int epoch = t.epoch();
                        ClusterKeys.Font[] fs = fonts.get();
                        String w = WORDS[(r + me) % WORDS.length];
                        ClusterKeys.Font f = fs[(r * 7 + me) % fs.length];
                        int[] keys = shape(t, f, w);
                        List<String> cs = clusters(w);
                        boolean any = false;
                        for (int k : keys) any |= k == ClusterKeys.STALE;
                        // (a sweep in between: the shape dropped, as shapeDetached drops it by the generation)
                        if (any || t.epoch() != epoch || f.epoch != epoch) {
                            stale.incrementAndGet();
                            continue;
                        }
                        for (int i = 0; i < keys.length; i++) {
                            E e = t.get(keys[i]);
                            if (e == null || !e.text.equals(cs.get(i))) {
                                // (only if no sweep came between the keys and this look)
                                if (t.epoch() == epoch) errors.incrementAndGet();
                            }
                        }
                        // (the same words again: the same keys, found with no lock)
                        int[] again = shape(t, f, w);
                        if (t.epoch() == epoch) {
                            for (int i = 0; i < keys.length; i++) if (again[i] != keys[i]) errors.incrementAndGet();
                        }
                        checked.incrementAndGet();
                    }
                } catch (Throwable x) {
                    x.printStackTrace();
                    errors.incrementAndGet();
                }
            });
            ts.add(th);
            th.start();
        }
        // (the app's thread: sweeps now and then, as keysSweep does under KEY_LOCK, the fonts made anew)
        Thread app = new Thread(() -> {
            try {
                start.await();
                for (int s = 0; s < sweeps; s++) {
                    for (int i = 0; i < 2000; i++) Thread.onSpinWait();
                    synchronized (lock) {
                        t.clear();
                        fonts.set(newFonts(t));
                    }
                }
            } catch (Throwable x) {
                x.printStackTrace();
                errors.incrementAndGet();
            } finally {
                done.set(true);
            }
        });
        app.start();
        start.countDown();
        for (Thread th : ts) th.join(30000);
        app.join(30000);
        boolean alive = app.isAlive();
        for (Thread th : ts) alive |= th.isAlive();
        check(!alive, "every thread ended (no deadlock)");
        check(errors.get() == 0, "no wrong key, no exception: " + errors.get());
        check(checked.get() > 0, "shapes checked: " + checked.get() + ", stale dropped: " + stale.get());
        System.out.println("  concurrent: " + checked.get() + " shapes checked, " + stale.get() + " dropped across "
                + sweeps + " sweeps, epoch " + t.epoch());

        // (with no sweep: every thread's keys for the same words the same, each cluster added once)
        KeyTable<E> u = new KeyTable<>(new Object());
        ClusterKeys.Font one = new ClusterKeys.Font(u.epoch());
        int[][][] got = new int[threads][][];
        List<Thread> us = new ArrayList<>();
        CountDownLatch go = new CountDownLatch(1);
        for (int n = 0; n < threads; n++) {
            final int me = n;
            Thread th = new Thread(() -> {
                try {
                    go.await();
                } catch (InterruptedException x) {
                    return;
                }
                int[][] mine = new int[WORDS.length][];
                for (int i = 0; i < WORDS.length; i++) {
                    int w = (i + me) % WORDS.length;
                    mine[w] = shape(u, one, WORDS[w]);
                }
                got[me] = mine;
            });
            us.add(th);
            th.start();
        }
        go.countDown();
        for (Thread th : us) th.join(30000);
        boolean same = true;
        for (int n = 1; n < threads; n++) {
            for (int w = 0; w < WORDS.length; w++) same &= java.util.Arrays.equals(got[0][w], got[n][w]);
        }
        check(same, "the same words, the same keys on every thread");
        java.util.HashSet<String> distinct = new java.util.HashSet<>();
        for (String w : WORDS) distinct.addAll(clusters(w));
        check(u.size() == distinct.size(), "each cluster added once: " + u.size() + " vs " + distinct.size());
    }

    /** The keys of a table's epoch as the clearing thread hands them over: made in {@link #epoch}, `PER` of them. */
    static final class Minted {
        final int epoch;

        Minted(int epoch) {
            this.epoch = epoch;
        }
    }

    /**
     * Readers looking keys up with no lock, tight against a thread clearing the table and adding keys again (as
     * keysSweep and the shapers do, under the lock): a key of an epoch looked up and found missing or another's says
     * the epoch moved on as it is read after, never the epoch it was made in (KeyTable.clear moves the epoch first).
     */
    static void tight() throws Exception {
        final int readers = 6, sweeps = 400000, per = 64;
        Object lock = new Object();
        KeyTable<E> t = new KeyTable<>(lock);
        AtomicReference<Minted> minted = new AtomicReference<>();
        synchronized (lock) {
            for (int i = 0; i < per; i++) t.append(new E("k", 15f, t.epoch(), i));
            minted.set(new Minted(t.epoch()));
        }
        AtomicInteger wrong = new AtomicInteger();
        AtomicLong missed = new AtomicLong();
        AtomicLong looks = new AtomicLong();
        AtomicBoolean done = new AtomicBoolean();
        CountDownLatch start = new CountDownLatch(1);
        List<Thread> ts = new ArrayList<>();
        for (int n = 0; n < readers; n++) {
            final int me = n;
            Thread th = new Thread(() -> {
                try {
                    start.await();
                    int k = me;
                    long mine = 0;
                    while (!done.get()) {
                        Minted m = minted.get();
                        k = (k + 7) % per;
                        E e = t.get(k);
                        // (an entry made in the epoch it is of, its key its style)
                        boolean right = e != null && e.weight == m.epoch && e.style == k;
                        if (!right) {
                            missed.incrementAndGet();
                            if (t.epoch() == m.epoch) wrong.incrementAndGet();
                        }
                        mine++;
                    }
                    looks.addAndGet(mine);
                } catch (Throwable x) {
                    x.printStackTrace();
                    wrong.incrementAndGet();
                }
            });
            ts.add(th);
            th.start();
        }
        Thread app = new Thread(() -> {
            try {
                start.await();
                for (int s = 0; s < sweeps; s++) {
                    synchronized (lock) {
                        t.clear();
                        for (int i = 0; i < per; i++) t.append(new E("k", 15f, t.epoch(), i));
                        minted.set(new Minted(t.epoch()));
                    }
                }
            } catch (Throwable x) {
                x.printStackTrace();
                wrong.incrementAndGet();
            } finally {
                done.set(true);
            }
        });
        app.start();
        start.countDown();
        app.join(60000);
        done.set(true);
        for (Thread th : ts) th.join(30000);
        boolean alive = app.isAlive();
        for (Thread th : ts) alive |= th.isAlive();
        check(!alive, "every thread ended");
        check(wrong.get() == 0, "a key missing or another's only once the epoch moved on: " + wrong.get());
        check(looks.get() > 0, "keys looked up: " + looks.get());
        System.out.println("  tight: " + looks.get() + " looks, " + missed.get() + " missed across " + sweeps
                + " sweeps (each with the epoch moved on), epoch " + t.epoch());
    }

    static ClusterKeys.Font[] newFonts(KeyTable<E> t) {
        ClusterKeys.Font[] fs = new ClusterKeys.Font[3];
        for (int i = 0; i < fs.length; i++) fs[i] = new ClusterKeys.Font(t.epoch());
        return fs;
    }

    public static void main(String[] args) throws Exception {
        single();
        full();
        concurrent();
        tight();
        if (failed > 0) {
            System.err.println("ClusterKeysTest: " + failed + " failed");
            System.exit(1);
        }
        System.out.println("ClusterKeysTest: OK");
    }
}
