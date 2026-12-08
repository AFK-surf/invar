package dev.invar;

import java.nio.charset.StandardCharsets;

/**
 * Which WebView profile (AndroidX WebKit's MULTI_PROFILE) each browser of a partition is made in, and when a profile
 * is deleted (NativeViews.Profiles drives it on the main thread; pure JDK: android/url/BrowserProfilesTest.java).
 *
 * <p>A partition kept for the run alone (`persistent` false, or the default partition "") has a profile of this run's
 * own: {@code invar-browser-tmp-<run>-<generation>}, never one a run before left behind nor reused once dropped. Those
 * of runs before (and the older {@code invar-browser-<random>-<n>} ones) are deleted as the first browser of a run
 * opens. A named partition kept on the device (`persistent` true) has {@code invar-browser-keep-<hash>}, the hash the
 * other hosts name its store by (browser_settings.h's mb_browser_partition_hash: SHA-256 of
 * "invar-browser-partition\n" and the partition, in lower-case hex), the same from one run to the next and never the
 * partition itself.
 *
 * <p>A drop deletes its kept profile from the device at once where this process has not used it (one never opened in
 * this run), else clears its data at once (cookies, storage) and leaves its deletion to the next run, which deletes it
 * before its first browser opens (the system's WebView deletes no profile its process has used). Nor does it say when
 * a deletion is on the disk (its list of profiles is written some seconds later; a process killed before keeps the old
 * one), so the profile is being deleted for the rest of the run: a browser of the partition asked to keep it is made in
 * the run's profile of it instead, never the old one nor a new one of the same name. A tombstone (Marks) is written
 * before the deletion and removed only by a run that starts with the profile gone; one that starts with it still
 * there deletes it again before its first browser opens, and keeps it being deleted for that run.
 *
 * <p>A profile the system's WebView did not list as a run started (a run's own, or a kept one it never wrote down) may
 * be made in a folder of one it lost (written in a run killed before its list was): a new one is cleared before its
 * first page loads (NativeViews.Profiles.prepare), so that none sees another's data.
 */
final class BrowserProfiles {
    static final String PREFIX = "invar-browser-";
    static final String TMP = PREFIX + "tmp-";
    static final String KEEP = PREFIX + "keep-";

    /** The system's profiles (ProfileStore), on the main thread. */
    interface Store {
        /** The names of the profiles there are. */
        java.util.List<String> names();

        /** Its cookies and storage cleared, its cookies written out (it loaded in this process if it was not). */
        void clear(String name);

        /**
         * It deleted, its folder too: whether it is gone (none there: gone); false where it could not be, as for one
         * loaded in this process (the system's WebView deletes only a profile no WebView, cookie manager or storage of
         * this process has used: one used is deleted by the next run).
         */
        boolean delete(String name);
    }

    /** The tombstones: the kept profiles being deleted, across runs (SharedPreferences on the device). */
    interface Marks {
        java.util.Set<String> load();

        /** `name` added to them, written at once (from any thread): whether it was. */
        boolean add(String name);

        /** `names` taken out of them, written at once (from any thread): whether they were. */
        boolean remove(java.util.Collection<String> names);

        /** The kept profiles made and not yet cleared whole (prepare): kept apart from the tombstones. */
        java.util.Set<String> loadUnready();

        /** `name` added to the unready, written at once: whether it was. */
        boolean addUnready(String name);

        /** `names` taken out of the unready, written at once: whether they were. */
        boolean removeUnready(java.util.Collection<String> names);
    }

    /** What a browser of `partition` is opened in: a profile of its own, the app's own WebView store, or none. */
    enum Where { PROFILE, APP_STORE, REFUSED }

    /**
     * Where a browser of `partition` opens, as the system's WebView can (`profiles`: MULTI_PROFILE; `clears`:
     * DELETE_BROWSING_DATA, a new profile cleared whole before its first page): in a profile where it can do both; in
     * the app's own WebView store, the default partition's alone, where it has no profiles at all (as before them);
     * else none (profiles that cannot be cleared whole keep none apart, the default partition's neither).
     */
    static Where where(boolean profiles, boolean clears, String partition) {
        if (profiles && clears) return Where.PROFILE;
        if (!profiles && (partition == null || partition.isEmpty())) return Where.APP_STORE;
        return Where.REFUSED;
    }

    /**
     * `partition`'s kept profile's tombstone written now, from any thread, before anything else of its drop (the
     * system's WebView not loaded yet, its window not focused yet, or no profiles in this run at all): the first run
     * with profiles deletes it before its first browser opens. None for the default partition (never kept).
     */
    static boolean tombstone(Marks marks, String partition) {
        return partition == null || partition.isEmpty() || marks.add(keepName(partition));
    }

    final Store store;
    final Marks marks;
    /** This run's own prefix for its run-only profiles. */
    final String run;
    int nextGen;
    boolean swept;
    /** The run-only profile of each partition now (one dropped: none, a new one for its next browser). */
    final java.util.HashMap<String, String> tmpNames = new java.util.HashMap<>();
    /** How many browsers are open in each profile. */
    final java.util.HashMap<String, Integer> users = new java.util.HashMap<>();
    /** The kept profiles being deleted (this run's drops, a run before's tombstones). */
    final java.util.LinkedHashSet<String> deleting = new java.util.LinkedHashSet<>();

    BrowserProfiles(Store store, Marks marks, String runHex) {
        this.store = store;
        this.marks = marks;
        this.run = TMP + runHex + "-";
    }

    /** The name the partition `p` is kept under on the device (never `p` itself). */
    static String keepName(String p) {
        return KEEP + partitionHash(p);
    }

    /** browser_settings.h's mb_browser_partition_hash: SHA-256 of the tag and `p`'s UTF-8, lower-case hex. */
    static String partitionHash(String p) {
        try {
            java.security.MessageDigest md = java.security.MessageDigest.getInstance("SHA-256");
            md.update("invar-browser-partition\n".getBytes(StandardCharsets.UTF_8));
            md.update((p == null ? "" : p).getBytes(StandardCharsets.UTF_8));
            StringBuilder b = new StringBuilder(64);
            for (byte x : md.digest())
                b.append(Character.forDigit((x >> 4) & 15, 16)).append(Character.forDigit(x & 15, 16));
            return b.toString();
        } catch (java.security.NoSuchAlgorithmException e) {
            throw new IllegalStateException(e);
        }
    }

    /** The profiles the system's WebView listed as this run started (sweep), before any of this run's was made. */
    final java.util.HashSet<String> listed = new java.util.HashSet<>();

    /**
     * Once a run, before its first browser: the run-only profiles of runs before deleted (never a kept one); each kept
     * one a tombstone names: still there, deleted again (cleared where it cannot be) and being deleted for this run,
     * its tombstone kept; gone, its tombstone removed (its deletion is on the disk).
     */
    void sweep() {
        if (swept) return;
        swept = true;
        listed.addAll(store.names());
        for (String n : listed) {
            if (!n.startsWith(PREFIX) || n.startsWith(KEEP) || n.startsWith(run)) continue;
            store.delete(n);
        }
        java.util.ArrayList<String> gone = new java.util.ArrayList<>();
        for (String n : marks.load()) {
            if (!n.startsWith(KEEP) || !listed.contains(n)) {
                gone.add(n);
                continue;
            }
            // (deleted before anything of it is used, which would keep it; cleared where it cannot be)
            if (!store.delete(n)) store.clear(n);
            deleting.add(n);
        }
        if (!gone.isEmpty()) marks.remove(gone);
        // (the unready: those still there; one gone, deleted, needs clearing no more)
        java.util.ArrayList<String> stale = new java.util.ArrayList<>();
        for (String n : marks.loadUnready()) {
            if (listed.contains(n)) unready.add(n);
            else stale.add(n);
        }
        if (!stale.isEmpty()) marks.removeUnready(stale);
    }

    /** The kept profiles made and not yet cleared whole, in a run before or this one (Marks' unready). */
    final java.util.HashSet<String> unready = new java.util.HashSet<>();

    /**
     * Whether profile `name` is to be cleared before it is used: not listed as this run started (made in this run, or
     * in a folder of one the system lost), or a kept one made and never cleared whole (a run killed, or its clearing
     * failed, after the system wrote it down).
     */
    boolean isNew(String name) {
        return !listed.contains(name) || unready.contains(name);
    }

    /**
     * The kept profile `name` about to be made: unready (on the device, before it is) till cleared() says it is not.
     * Whether it may be made: false where its mark could not be written (none made then).
     */
    boolean making(String name) {
        if (broken.contains(name)) return false;
        if (!name.startsWith(KEEP) || unready.contains(name)) return true;
        if (!marks.addUnready(name)) {
            broken.add(name);
            return false;
        }
        unready.add(name);
        return true;
    }

    /**
     * The kept profiles whose unready mark could not be written or taken off in this process: neither made nor used
     * again in it (what the device holds of them read anew by the next run).
     */
    final java.util.HashSet<String> broken = new java.util.HashSet<>();

    /**
     * Profile `name` cleared whole: no longer unready. Whether it may be used: false where its mark could not be
     * taken off the device (kept unready, cleared again by the next run; none loaded in it now).
     */
    boolean cleared(String name) {
        if (broken.contains(name)) return false;
        if (!unready.contains(name)) return true;
        if (!marks.removeUnready(java.util.Collections.singleton(name))) {
            broken.add(name);
            return false;
        }
        unready.remove(name);
        return true;
    }

    /**
     * The profile a browser of `partition` opened now is made in (`keep`: asked to keep it on the device): counted as
     * open in it till letGo. A kept one being deleted: the run's own of the partition instead.
     */
    String use(String partition, boolean keep) {
        sweep();
        String p = partition == null ? "" : partition;
        String name;
        if (keep && !p.isEmpty() && !deleting.contains(keepName(p))) {
            name = keepName(p);
        } else {
            name = tmpNames.get(p);
            if (name == null) {
                name = run + (++nextGen);
                tmpNames.put(p, name);
            }
        }
        users.merge(name, 1, Integer::sum);
        return name;
    }

    /** A browser of profile `name` not made after all (its WebView refused it): not counted as open. */
    void unuse(String name) {
        letGo(name);
    }

    /**
     * A browser of profile `name` closed: a profile dropped deleted once none of its browsers is open (where the
     * system's WebView lets it: else by the next run).
     */
    void letGo(String name) {
        Integer n = users.get(name);
        int left = n == null ? 0 : n - 1;
        if (left > 0) {
            users.put(name, left);
            return;
        }
        users.remove(name);
        if (name.startsWith(KEEP)) {
            if (deleting.contains(name)) store.delete(name);
        } else if (!tmpNames.containsValue(name)) {
            store.delete(name);
        }
    }

    /** Whether a browser is open in profile `name`. */
    boolean open(String name) {
        return users.containsKey(name);
    }

    /**
     * `partition`'s data let go of: its run-only profile cleared and a new one for its next browser (the old one
     * deleted once none of its browsers is open, or by the next run); its kept one (a named partition's) deleted from
     * the device at once where this process has not used it (a run before's: one never opened in this run), else
     * cleared now and deleted by the next run; being deleted for the rest of the run, its tombstone kept till a run
     * starts with it gone.
     */
    void drop(String partition) {
        sweep();
        String p = partition == null ? "" : partition;
        String tmp = tmpNames.remove(p);
        if (tmp != null && (open(tmp) || !store.delete(tmp))) store.clear(tmp);
        if (p.isEmpty()) return;
        String k = keepName(p);
        deleting.add(k);
        marks.add(k);
        // (deleted before anything of it is used, which keeps it till the next run; cleared now where it cannot be)
        if (open(k) || !store.delete(k)) store.clear(k);
    }
}
