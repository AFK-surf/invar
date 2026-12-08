package dev.invar;

/**
 * Runs on a JVM without Android; see scripts/check-android-host.sh. BrowserProfiles: which WebView profile each
 * browser is made in, kept ones named as the other hosts name their stores (mb_browser_partition_hash), and the drop
 * and tombstone state machine across runs, against a store and tombstones of the test's own.
 */
public final class BrowserProfilesTest {
    private static int failures;

    private static void expect(String name, Object actual, Object expected) {
        if (!java.util.Objects.equals(actual, expected)) {
            System.err.println("FAIL " + name + ": got " + actual + ", expected " + expected);
            failures++;
        }
    }

    /**
     * Profiles on "the device": each with its data (a cookie's worth); one used in this process (`held`: a browser made
     * in it, or cleared) cannot be deleted till the next process (newProcess), as the system's WebView has it.
     */
    static final class FakeStore implements BrowserProfiles.Store {
        final java.util.TreeMap<String, String> data = new java.util.TreeMap<>();
        final java.util.HashSet<String> held = new java.util.HashSet<>();
        final java.util.ArrayList<String> log = new java.util.ArrayList<>();

        public java.util.List<String> names() {
            return new java.util.ArrayList<>(data.keySet());
        }

        public void clear(String name) {
            log.add("clear " + name);
            held.add(name);
            data.put(name, "");
        }

        void newProcess() {
            held.clear();
        }

        public boolean delete(String name) {
            log.add("delete " + name);
            if (held.contains(name)) return false;
            data.remove(name);
            return true;
        }

        /** A browser made in `name` writes its data (getOrCreateProfile, a cookie set). */
        void write(String name, String v) {
            data.put(name, v);
        }
    }

    static class FakeMarks implements BrowserProfiles.Marks {
        final java.util.TreeSet<String> saved = new java.util.TreeSet<>();
        boolean refuse;

        public java.util.Set<String> load() {
            return new java.util.TreeSet<>(saved);
        }

        public boolean add(String name) {
            if (refuse) return false;
            saved.add(name);
            return true;
        }

        public boolean remove(java.util.Collection<String> names) {
            if (refuse) return false;
            saved.removeAll(names);
            return true;
        }

        final java.util.TreeSet<String> unready = new java.util.TreeSet<>();

        public java.util.Set<String> loadUnready() {
            return new java.util.TreeSet<>(unready);
        }

        boolean refuseUnready;

        // (as Android's SharedPreferences: the change kept in memory, its commit failed)
        public boolean addUnready(String name) {
            unready.add(name);
            return !refuseUnready;
        }

        public boolean removeUnready(java.util.Collection<String> names) {
            unready.removeAll(names);
            return !refuseUnready;
        }
    }

    public static void main(String[] args) {
        // names: the other hosts' hash of the tag and the partition, never the partition itself
        String ka = BrowserProfiles.keepName("acct-a"), kb = BrowserProfiles.keepName("acct-b");
        expect("keep name", BrowserProfiles.partitionHash("alice@example.com"),
                sha("invar-browser-partition\nalice@example.com"));
        expect("keep prefix", ka.startsWith("invar-browser-keep-") && ka.length() == 19 + 64, true);
        expect("keep names differ", ka.equals(kb), false);
        expect("keep name stable", BrowserProfiles.keepName("acct-a"), ka);
        expect("keep name has no partition", ka.contains("acct"), false);
        expect("utf-8 partition", BrowserProfiles.partitionHash("café"), sha("invar-browser-partition\ncafé"));

        FakeStore st = new FakeStore();
        FakeMarks mk = new FakeMarks();
        // a run before's leftovers: its run-only profiles and an older random one deleted, a kept one never
        st.write("invar-browser-tmp-old-1", "x");
        st.write("invar-browser-1f2e3d-2", "x");
        st.write(ka, "a-cookie");
        st.write("someone-else", "x");
        BrowserProfiles run1 = new BrowserProfiles(st, mk, "r1");
        String a1 = run1.use("acct-a", true);
        st.held.add(a1);
        expect("kept profile reused", a1, ka);
        expect("sweep", st.names(), sorted("someone-else", ka));
        expect("kept data survives the sweep", st.data.get(ka), "a-cookie");
        String b1 = run1.use("acct-b", true);
        st.write(b1, "b-cookie");
        st.held.add(b1);
        expect("b kept", b1, kb);
        // run-only: a run's own name, the same for its partition, apart from the kept one
        String t1 = run1.use("acct-a", false);
        st.write(t1, "t");
        st.held.add(t1);
        expect("tmp name", t1, "invar-browser-tmp-r1-1");
        expect("tmp reused", run1.use("acct-a", false), t1);
        expect("default never kept", run1.use("", true), "invar-browser-tmp-r1-2");
        expect("listed at start: not new", run1.isNew(ka), false);
        expect("a run's own: new", run1.isNew(t1), true);
        expect("b made in this run: new", run1.isNew(kb), true);

        // a drop with a browser of it open: cleared now, being deleted for the rest of the run, its tombstone written; a
        // browser asked to keep it meanwhile has the run's profile, never the old one nor a new one of its name
        run1.drop("acct-a");
        expect("cleared at once", st.data.get(ka), "");
        expect("being deleted", run1.deleting.contains(ka), true);
        expect("tombstone", mk.saved.contains(ka), true);
        String during = run1.use("acct-a", true);
        expect("kept while deleting: the run's", during.startsWith("invar-browser-tmp-r1-"), true);
        expect("not the old tmp", during.equals(t1), false);
        expect("old tmp cleared", st.data.get(t1), "");
        run1.letGo(a1);
        expect("used in this process: still there after the last closes", st.data.containsKey(ka), true);
        expect("tombstone kept for the run", mk.saved.contains(ka), true);
        expect("still the run's after it closed", run1.use("acct-a", true).startsWith("invar-browser-tmp-r1-"), true);
        expect("b untouched by a's drop", st.data.get(kb), "b-cookie");

        // the next run deletes it before anything of it is used; that run keeps it being deleted (its deletion maybe
        // not written down); the run after, starting with it gone, removes the tombstone and keeps it anew
        st.newProcess();
        BrowserProfiles run2 = new BrowserProfiles(st, mk, "r2");
        run2.sweep();
        expect("deleted at the next start", st.data.containsKey(ka), false);
        expect("deleted, not cleared (which would keep it)", st.log.get(st.log.size() - 1), "delete " + ka);
        expect("next start: tombstone kept", mk.saved.contains(ka), true);
        expect("next start: the run's", run2.use("acct-a", true).startsWith("invar-browser-tmp-r2-"), true);
        expect("run1's tmp swept", st.names().stream().anyMatch(n -> n.startsWith("invar-browser-tmp-r1-")), false);
        expect("b kept across runs", st.data.get(kb), "b-cookie");
        st.newProcess();
        BrowserProfiles run3 = new BrowserProfiles(st, mk, "r3");
        run3.sweep();
        expect("gone at start: tombstone removed", mk.saved.isEmpty(), true);
        expect("kept again", run3.use("acct-a", true), ka);
        expect("kept again is new (cleared before use)", run3.isNew(ka), true);

        // a deletion the system's WebView did not write down (killed at once): listed again, deleted again
        st.write(ka, "a-again");
        st.newProcess();
        BrowserProfiles run4 = new BrowserProfiles(st, mk, "r4");
        run4.drop("acct-a");
        expect("cold drop: deleted at once", st.data.containsKey(ka), false);
        expect("cold drop: not loaded first", st.log.get(st.log.size() - 1), "delete " + ka);
        expect("cold drop: tombstone", mk.saved.contains(ka), true);
        expect("cold drop: the run's after", run4.use("acct-a", true).startsWith("invar-browser-tmp-r4-"), true);
        st.write(ka, "a-again");
        st.newProcess();
        BrowserProfiles run5 = new BrowserProfiles(st, mk, "r5");
        run5.sweep();
        expect("not written down: deleted again", st.data.containsKey(ka), false);
        expect("not written down: tombstone kept", mk.saved.contains(ka), true);
        expect("b untouched", st.data.get(kb), "b-cookie");

        // a deletion refused at start too (held: another process's): cleared, being deleted for the run, tombstone kept
        st.write(ka, "zombie");
        st.newProcess();
        st.held.add(ka);
        BrowserProfiles run6 = new BrowserProfiles(st, mk, "r6");
        expect("refused at start: run's", run6.use("acct-a", true).startsWith("invar-browser-tmp-r6-"), true);
        expect("refused at start: cleared", st.data.get(ka), "");
        expect("tombstone stays", mk.saved.contains(ka), true);

        // a drop whose tombstone cannot be written: still deleted, still apart for the run
        FakeStore st7 = new FakeStore();
        FakeMarks mk7 = new FakeMarks();
        st7.write(kb, "b");
        mk7.refuse = true;
        BrowserProfiles run7 = new BrowserProfiles(st7, mk7, "r7");
        run7.drop("acct-b");
        expect("unwritten tombstone: deleted", st7.data.containsKey(kb), false);
        expect("unwritten tombstone: being deleted for the run", run7.use("acct-b", true).startsWith("invar-browser-tmp-"), true);
        // the default partition dropped: its run-only profile alone
        BrowserProfiles run8 = new BrowserProfiles(new FakeStore(), new FakeMarks(), "r8");
        String d = run8.use("", false);
        run8.letGo(d);
        run8.drop("");
        expect("default drop: a new one", run8.use("", false).equals(d), false);
        expect("default drop: no tombstone", run8.marks.load().isEmpty(), true);
        // a tombstone of no kept profile (not ours): let go of
        FakeMarks mk9 = new FakeMarks();
        mk9.saved.add("something-else");
        new BrowserProfiles(new FakeStore(), mk9, "r9").sweep();
        expect("stray tombstone let go", mk9.saved.isEmpty(), true);

        // a drop before the window had the focus, or in a run with no profiles at all: its tombstone written at once,
        // with no BrowserProfiles of the run; the first run with profiles deletes it before any browser, and keeps it
        // being deleted for that run
        FakeStore st10 = new FakeStore();
        FakeMarks mk10 = new FakeMarks();
        st10.write(ka, "a");
        st10.write(kb, "b");
        expect("early tombstone written", BrowserProfiles.tombstone(mk10, "acct-a"), true);
        expect("early tombstone: the kept name", mk10.saved, new java.util.TreeSet<>(java.util.Arrays.asList(ka)));
        expect("no tombstone for the default partition", BrowserProfiles.tombstone(mk10, "") && mk10.saved.size() == 1, true);
        st10.newProcess();
        BrowserProfiles run10 = new BrowserProfiles(st10, mk10, "r10");
        run10.sweep();
        expect("early tombstone: deleted at the next start", st10.data.containsKey(ka), false);
        expect("early tombstone: b kept", st10.data.get(kb), "b");
        expect("early tombstone: the run's for it", run10.use("acct-a", true).startsWith("invar-browser-tmp-r10-"), true);
        // (and the drop itself, once the run gets to it, keeps the tombstone written first: none lost, none twice)
        run10.drop("acct-a");
        expect("early tombstone then drop: one", mk10.saved.size(), 1);
        // a tombstone added by another thread while a run sweeps is not lost (only those taken out are removed)
        FakeStore st11 = new FakeStore();
        FakeMarks mk11 = new FakeMarks() {
            @Override
            public boolean remove(java.util.Collection<String> names) {
                add(kb);
                return super.remove(names);
            }
        };
        mk11.saved.add(ka);
        new BrowserProfiles(st11, mk11, "r11").sweep();
        expect("concurrent tombstone kept", mk11.saved, new java.util.TreeSet<>(java.util.Arrays.asList(kb)));

        // where a browser opens: a profile where the system's WebView has them and clears one whole; the app's own
        // store for the default partition alone where it has no profiles at all; else none, the default's neither
        expect("profiles, cleared whole: a profile", BrowserProfiles.where(true, true, ""), BrowserProfiles.Where.PROFILE);
        expect("profiles, cleared whole, named", BrowserProfiles.where(true, true, "a"), BrowserProfiles.Where.PROFILE);
        expect("profiles not cleared whole: default refused", BrowserProfiles.where(true, false, ""), BrowserProfiles.Where.REFUSED);
        expect("profiles not cleared whole: named refused", BrowserProfiles.where(true, false, "a"), BrowserProfiles.Where.REFUSED);
        expect("no profiles: default in the app's store", BrowserProfiles.where(false, false, ""), BrowserProfiles.Where.APP_STORE);
        expect("no profiles: named refused", BrowserProfiles.where(false, false, "a"), BrowserProfiles.Where.REFUSED);

        // a kept profile marked unready before it is made, the system writing it down and the process killed before
        // its clearing ended: the next run clears it again though it is listed; once cleared, not again
        FakeStore st12 = new FakeStore();
        FakeMarks mk12 = new FakeMarks();
        BrowserProfiles run12 = new BrowserProfiles(st12, mk12, "r12");
        String k12 = run12.use("acct-a", true);
        expect("new kept one: new", run12.isNew(k12), true);
        run12.making(k12);
        expect("unready written before it is made", mk12.unready.contains(k12), true);
        st12.write(k12, "");
        st12.newProcess();
        BrowserProfiles run13 = new BrowserProfiles(st12, mk12, "r13");
        run13.sweep();
        expect("listed but unready: cleared again", run13.isNew(k12), true);
        run13.cleared(k12);
        expect("cleared: no longer unready", mk12.unready.isEmpty(), true);
        st12.newProcess();
        BrowserProfiles run14 = new BrowserProfiles(st12, mk12, "r14");
        run14.sweep();
        expect("listed and cleared: not new", run14.isNew(k12), false);
        // an unready one deleted meanwhile (gone from the list): its mark let go of
        mk12.unready.add(kb);
        BrowserProfiles run15 = new BrowserProfiles(st12, mk12, "r15");
        run15.sweep();
        expect("stale unready let go", mk12.unready.contains(kb), false);
        // a run's own profile is never marked (its name never used again)
        String t15 = run15.use("x", false);
        run15.making(t15);
        expect("run-only never unready", mk12.unready.contains(t15), false);
        // its mark not written: not made; its mark not taken off: not used (kept unready, cleared again next run)
        FakeStore st16 = new FakeStore();
        FakeMarks mk16 = new FakeMarks();
        BrowserProfiles run16 = new BrowserProfiles(st16, mk16, "r16");
        String k16 = run16.use("acct-a", true);
        mk16.refuseUnready = true;
        expect("unready not written: not made", run16.making(k16), false);
        expect("unready not written: not unready in this run's memory", run16.unready.contains(k16), false);
        // (its mark kept in the preferences' memory all the same: a retry in this process is refused still)
        mk16.refuseUnready = false;
        expect("unready not written, retried in the process: still not made", run16.making(k16), false);
        // a mark written, then not taken off: not used, and not on a retry in the process either
        String k17 = run16.use("acct-b", true);
        expect("unready written: made", run16.making(k17), true);
        mk16.refuseUnready = true;
        expect("unready not taken off: not used", run16.cleared(k17), false);
        expect("unready not taken off: still new", run16.isNew(k17), true);
        mk16.refuseUnready = false;
        expect("unready not taken off, retried in the process: still not used", run16.cleared(k17), false);
        expect("retried making: refused too", run16.making(k17), false);
        // the next run reads the device anew: still unready there, cleared again, then usable
        mk16.unready.add(k17);
        st16.write(k17, "");
        st16.newProcess();
        BrowserProfiles run17 = new BrowserProfiles(st16, mk16, "r17");
        run17.sweep();
        expect("next run: unready, cleared again", run17.isNew(k17), true);
        expect("next run: taken off, used", run17.cleared(k17), true);
        expect("taken off", mk16.unready.contains(k17), false);
        if (failures > 0) {
            System.err.println("BrowserProfilesTest: " + failures + " failed");
            System.exit(1);
        }
        System.out.println("BrowserProfilesTest: ok");
    }

    static java.util.List<String> sorted(String... a) {
        java.util.ArrayList<String> l = new java.util.ArrayList<>(java.util.Arrays.asList(a));
        java.util.Collections.sort(l);
        return l;
    }

    static String sha(String s) {
        try {
            byte[] d = java.security.MessageDigest.getInstance("SHA-256").digest(s.getBytes(java.nio.charset.StandardCharsets.UTF_8));
            StringBuilder b = new StringBuilder();
            for (byte x : d) b.append(String.format("%02x", x));
            return b.toString();
        } catch (Exception e) {
            throw new RuntimeException(e);
        }
    }
}
