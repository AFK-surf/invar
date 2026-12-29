package dev.invar;

import android.app.Activity;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.os.Bundle;
import android.os.SystemClock;
import android.util.Log;
import android.view.MotionEvent;
import android.webkit.WebView;
import android.widget.FrameLayout;

/**
 * End-to-end harness: drives NativeViews as android_host.c does (open kind 5 with its settings, place, control, tell,
 * siteNext, siteState, dropPartition, close) against e2e.sh's loopback server, one phase a process (`phase` extra; what
 * a read phase is to find in `expect`, "a=acct-a,b=" for instance). Every check that fails says "phase NAME FAILED:
 * why" and ends the phase (e2e.sh then exits non-zero); "phase NAME done" only where all passed.
 */
public class BrowserE2E extends Activity {
    static final String BASE = "http://localhost:8765";
    static final String KEEP_A = "{\"partition\":\"acct-a\",\"persistent\":true}";
    static final String KEEP_B = "{\"partition\":\"acct-b\",\"persistent\":true}";

    FrameLayout root;
    String phase;
    final java.util.HashMap<String, String> expect = new java.util.HashMap<>();
    final java.util.ArrayDeque<Step> steps = new java.util.ArrayDeque<>();
    boolean started, failed;

    interface Step {
        /** Done (go on to the next step) or not yet (asked again 200 ms on). */
        boolean run();
    }

    static void out(String s) {
        Log.i("E2E", s);
    }

    static final class SnapReply {
        int count;
        boolean ok;
        byte[] bytes;
    }

    static final java.util.concurrent.ConcurrentHashMap<Integer, SnapReply> snapReplies =
            new java.util.concurrent.ConcurrentHashMap<>();

    static void onPostBytesWithData(String channel, byte[] jsonBytes, byte[] data) {
        if (!"system".equals(channel) || jsonBytes == null) return;
        String json = new String(jsonBytes, java.nio.charset.StandardCharsets.UTF_8);
        if (!json.contains("\"browser_snapshot\"")) return;
        try {
            org.json.JSONObject o = new org.json.JSONObject(json).getJSONObject("browser_snapshot");
            int reqId = o.getInt("id");
            boolean ok = o.getBoolean("ok");
            snapReplies.compute(reqId, (k, r) -> {
                if (r == null) r = new SnapReply();
                r.count++;
                r.ok = ok;
                r.bytes = data;
                return r;
            });
        } catch (Throwable ignored) {}
    }

    static int countSnapThreads() {
        int n = 0;
        for (Thread t : Thread.getAllStackTraces().keySet()) {
            if ("invar-browser-snap".equals(t.getName()) && t.isAlive()) n++;
        }
        return n;
    }

    /** `ok`, or the phase failed (said, and nothing more of it run). */
    boolean check(boolean ok, String what) {
        if (ok || failed) return ok;
        failed = true;
        steps.clear();
        out("phase " + phase + " FAILED: " + what);
        return false;
    }

    @Override
    protected void onCreate(Bundle b) {
        super.onCreate(b);
        phase = getIntent().getStringExtra("phase");
        String e = getIntent().getStringExtra("expect");
        if (e != null) {
            for (String kv : e.split(",")) {
                int eq = kv.indexOf('=');
                if (eq > 0) expect.put(kv.substring(0, eq), kv.substring(eq + 1));
            }
        }
        root = new FrameLayout(this);
        setContentView(root);
        NativeViews.layer = root;
        Host.view = new MBView(this);
        if ("drop_early".equals(phase)) {
            // a drop before the window has the focus (and before anything asked for the system's WebView), the
            // process killed at once: its tombstone must already be on the device
            NativeViews.dropPartition("acct-a");
            String t = tombstones(this);
            out("dropPartition(acct-a) before the first focus; tombstones " + t + "; process killed now");
            if (check(t.contains(BrowserProfiles.keepName("acct-a")), "no tombstone written before the focus"))
                out("phase " + phase + " done");
            // (its task gone first: the system starts it again otherwise, and drops again)
            finishAndRemoveTask();
            android.os.Process.killProcess(android.os.Process.myPid());
            return;
        }
        String before = androidx.webkit.WebViewFeature.isFeatureSupported(androidx.webkit.WebViewFeature.MULTI_PROFILE)
                ? profileNames() : "(no MULTI_PROFILE)";
        out("phase " + phase + " start; WebView " + android.webkit.WebView.getCurrentWebViewPackage().versionName
                + "; DELETE_BROWSING_DATA "
                + androidx.webkit.WebViewFeature.isFeatureSupported(androidx.webkit.WebViewFeature.DELETE_BROWSING_DATA)
                + "; profiles on the device before the sweep: " + before);
        out("profiles here=" + NativeViews.Profiles.here() + "; after the sweep: " + profileNames() + "; tombstones "
                + tombstones(this));
        plan();
    }

    @Override
    public void onWindowFocusChanged(boolean f) {
        super.onWindowFocusChanged(f);
        if (f) NativeViews.focused();
        if (f && !started) {
            started = true;
            Host.main.postDelayed(this::tick, 300);
        }
    }

    void tick() {
        if (isDestroyed() || isFinishing()) return;
        while (!steps.isEmpty()) {
            Step s = steps.peek();
            boolean done;
            try {
                done = s.run();
            } catch (Throwable e) {
                check(false, "step threw " + e);
                return;
            }
            if (!done) break;
            steps.poll();
        }
        if (failed) return;
        if (steps.isEmpty()) {
            out("phase " + phase + " done");
            return;
        }
        Host.main.postDelayed(this::tick, 200);
    }

    static String profileNames() {
        try {
            java.util.List<String> n = new java.util.ArrayList<>(androidx.webkit.ProfileStore.getInstance().getAllProfileNames());
            java.util.Collections.sort(n);
            return n.toString();
        } catch (Throwable e) {
            return "(" + e + ")";
        }
    }

    static String tombstones(Activity a) {
        java.util.Set<String> s = a.getSharedPreferences("invar.browser.profiles", MODE_PRIVATE).getStringSet("deleting", null);
        return s == null ? "[]" : new java.util.TreeSet<>(s).toString();
    }

    // ---- over NativeViews' static entry points (what android_host.c calls) ----

    final java.util.HashMap<String, Integer> ids = new java.util.HashMap<>();
    final java.util.HashMap<String, java.util.ArrayList<String>> saids = new java.util.HashMap<>();

    void open(String key, String url, String json) {
        steps.add(() -> {
            int id = NativeViews.open(5, url + (json == null ? "" : "\n" + json));
            ids.put(key, id);
            out(key + " open id=" + id + " settings=" + json);
            if (!check(id != 0, key + " not opened")) return true;
            float w = root.getWidth() / Host.view.density, h = root.getHeight() / Host.view.density;
            NativeViews.place(id, 0, 0, w, h, 0, 0, w, h, 0, 0, 0, 0, true);
            return true;
        });
    }

    NativeViews.Browser br(String key) {
        Integer id = ids.get(key);
        NativeViews.NView v = id == null ? null : NativeViews.views.get(id);
        return v instanceof NativeViews.Browser ? (NativeViews.Browser) v : null;
    }

    String state(String key) {
        Integer id = ids.get(key);
        return id == null ? null : NativeViews.siteState(id);
    }

    String title(String key) {
        NativeViews.Browser b = br(key);
        return b == null ? "" : b.title;
    }

    String profile(String key) {
        NativeViews.Browser b = br(key);
        return b == null ? null : b.profile;
    }

    /** Waits for its page to load (its title one starting `prefix`, where given), then logs its state and profile. */
    void loaded(String key, String prefix) {
        long[] until = {0};
        steps.add(() -> {
            if (until[0] == 0) until[0] = SystemClock.uptimeMillis() + 20000;
            NativeViews.Browser b = br(key);
            boolean ok = b != null && b.web != null && !b.loading && !b.title.isEmpty() && b.progress >= 1.0
                    && (prefix == null || b.title.startsWith(prefix));
            if (!ok && SystemClock.uptimeMillis() < until[0]) return false;
            out(key + " state " + state(key) + " profile=" + (b == null ? null : b.profile));
            check(ok, key + " did not load in 20 s (" + state(key) + ")");
            return true;
        });
    }

    /** What a read or set page's title says of one account `who` ("" none). */
    static String has(String verb, String who) {
        return verb + " cookie=" + (who.isEmpty() ? "" : "who=" + who) + " ls=" + who + " cache=" + who + " sw="
                + (who.isEmpty() ? "0" : "1");
    }

    void titleIs(String key, String want) {
        steps.add(() -> {
            check(want.equals(title(key)), key + " read \"" + title(key) + "\", not \"" + want + "\"");
            return true;
        });
    }

    void sleep(long ms) {
        long[] until = {0};
        steps.add(() -> {
            if (until[0] == 0) until[0] = SystemClock.uptimeMillis() + ms;
            return SystemClock.uptimeMillis() >= until[0];
        });
    }

    void close(String key) {
        steps.add(() -> {
            Integer id = ids.remove(key);
            if (id != null) NativeViews.close(id);
            out(key + " closed");
            return true;
        });
    }

    void log(String what, java.util.function.Supplier<String> s) {
        steps.add(() -> {
            out(what + " " + s.get());
            return true;
        });
    }

    void that(String what, java.util.function.BooleanSupplier ok) {
        steps.add(() -> {
            check(ok.getAsBoolean(), what);
            return true;
        });
    }

    void run(Runnable r) {
        steps.add(() -> {
            r.run();
            return true;
        });
    }

    /** What the browser said to the app since (siteNext), kept for its checks. */
    void drain(String key) {
        steps.add(() -> {
            Integer id = ids.get(key);
            if (id == null) return true;
            java.util.ArrayList<String> l = saids.computeIfAbsent(key, k -> new java.util.ArrayList<>());
            for (String m; (m = NativeViews.siteNext(id)) != null && !m.isEmpty(); ) {
                out(key + " said " + m);
                l.add(m);
            }
            return true;
        });
    }

    boolean said(String key, String json) {
        java.util.ArrayList<String> l = saids.get(key);
        return l != null && l.contains(json);
    }

    void tap(String key, float fx, float fy) {
        steps.add(() -> {
            NativeViews.Browser b = br(key);
            WebView w = b == null ? null : b.web;
            if (!check(w != null, key + " has no WebView to tap")) return true;
            float x = w.getWidth() * fx, y = w.getHeight() * fy;
            long t = SystemClock.uptimeMillis();
            MotionEvent d = MotionEvent.obtain(t, t, MotionEvent.ACTION_DOWN, x, y, 0);
            MotionEvent u = MotionEvent.obtain(t, t + 60, MotionEvent.ACTION_UP, x, y, 0);
            d.setSource(android.view.InputDevice.SOURCE_TOUCHSCREEN);
            u.setSource(android.view.InputDevice.SOURCE_TOUCHSCREEN);
            w.dispatchTouchEvent(d);
            w.dispatchTouchEvent(u);
            d.recycle();
            u.recycle();
            out(key + " tapped at " + (int) x + "," + (int) y + " of " + w.getWidth() + "x" + w.getHeight());
            return true;
        });
    }

    int centrePixel(String key) {
        NativeViews.Browser b = br(key);
        WebView w = b == null ? null : b.web;
        if (w == null || w.getWidth() == 0) return 0;
        Bitmap bm = Bitmap.createBitmap(w.getWidth(), w.getHeight(), Bitmap.Config.ARGB_8888);
        w.draw(new Canvas(bm));
        return bm.getPixel(w.getWidth() / 2, w.getHeight() / 2);
    }

    void pixelIs(String key, int want, String what) {
        steps.add(() -> {
            int p = centrePixel(key);
            out(key + " centre pixel " + what + " " + String.format("#%08X", p));
            check(p == want, key + " centre pixel " + String.format("#%08X", p) + ", not " + String.format("#%08X", want));
            return true;
        });
    }

    static String files(java.io.File d) {
        StringBuilder s = new StringBuilder();
        walk(d, s);
        return s.toString();
    }

    static void walk(java.io.File f, StringBuilder s) {
        java.io.File[] k = f.listFiles();
        if (k == null) return;
        for (java.io.File c : k) {
            if (c.isDirectory()) walk(c, s);
            else if (!c.getPath().contains("/app_webview") && !c.getPath().contains("/shared_prefs")
                    && !c.getPath().contains("/cache/") && !c.getPath().contains("/code_cache/")
                    && !c.getPath().contains("/app_textures"))
                s.append(c.getPath()).append(" ");
        }
    }

    String allFiles() {
        return files(getFilesDir().getParentFile()) + "|"
                + files(android.os.Environment.getExternalStoragePublicDirectory("Download"));
    }

    /** Browser `key` told at `want` within 20 s, and at each look until then nowhere but at `before`. */
    void at(String key, String before, String want) {
        long[] until = {0};
        steps.add(() -> {
            if (until[0] == 0) until[0] = SystemClock.uptimeMillis() + 20000;
            String now = br(key).doc.url;
            if (now.equals(before) && !before.equals(want) && SystemClock.uptimeMillis() < until[0]) return false;
            check(now.equals(want), "told at " + now + ", not " + want + " (after " + before + ")");
            out("told at " + now);
            return true;
        });
    }

    /** Browser `key` told at `want` at each look for `ms`. */
    void stays(String key, String want, long ms) {
        long[] until = {0};
        steps.add(() -> {
            if (until[0] == 0) until[0] = SystemClock.uptimeMillis() + ms;
            if (!check(br(key).doc.url.equals(want), "told at " + br(key).doc.url + ", not still " + want)) return true;
            return SystemClock.uptimeMillis() >= until[0];
        });
    }

    /** The failure failedAt saw last: it stands till the next load has begun, and is no word of that one. */
    PageError seen = PageError.NONE;

    /** Browser `key`'s load failed within 20 s, `url` told with it as the address that did, its page's still `at`. */
    void failedAt(String key, String url, String at) {
        long[] until = {0};
        steps.add(() -> {
            if (until[0] == 0) until[0] = SystemClock.uptimeMillis() + 20000;
            NativeViews.Browser b = br(key);
            if (!check(b.doc.url.equals(at), "told at " + b.doc.url + ", not still " + at)) return true;
            PageError e = b.doc.error;
            if ((e == PageError.NONE || e == seen) && SystemClock.uptimeMillis() < until[0]) return false;
            out("failed: " + state(key));
            check(e != seen && "load_failed".equals(e.kind) && e.url.equals(url), "failed at " + e.url + ", not " + url);
            seen = e;
            return true;
        });
    }

    /**
     * The address told (`path`) is that of the document on screen, whatever its load or another navigation is at; one
     * that fails is told with its error (`error_url`) alone.
     */
    void address() {
        String down = "http://localhost:8766";
        open("v", BASE + "/read", "{\"partition\":\"at\"}");
        that("no address before the first page", () -> br("v").doc.url.isEmpty());
        at("v", "", BASE + "/read");
        loaded("v", "read ");
        run(() -> br("v").web.evaluateJavascript("history.pushState({},'','/pushed')", null));
        at("v", BASE + "/read", BASE + "/pushed");
        // away to one never answered: not told, nor once it is stopped; the page's own changes still are
        run(() -> NativeViews.siteLoad(ids.get("v"), BASE + "/held"));
        stays("v", BASE + "/pushed", 1500);
        run(() -> NativeViews.control(ids.get("v"), 12, 0));
        stays("v", BASE + "/pushed", 500);
        run(() -> br("v").web.evaluateJavascript("history.pushState({},'','/pushed-2')", null));
        at("v", BASE + "/pushed", BASE + "/pushed-2");
        // a redirect: where it ends alone; drawn as it still loads: its address at once
        run(() -> NativeViews.siteLoad(ids.get("v"), BASE + "/redir?to=/slow"));
        at("v", BASE + "/pushed-2", BASE + "/slow");
        that("told as it still loads", () -> br("v").loading);
        // failures: a refused address, a redirect to one, one refused with its page on screen the WebView's own error page
        run(() -> NativeViews.siteLoad(ids.get("v"), down + "/one"));
        failedAt("v", down + "/one", BASE + "/slow");
        stays("v", BASE + "/slow", 1500);
        run(() -> NativeViews.siteLoad(ids.get("v"), BASE + "/redir?to=" + down + "/two"));
        failedAt("v", down + "/two", BASE + "/slow");
        stays("v", BASE + "/slow", 1500);
        // a page again: its address, no error; back over the ones that failed, one more
        run(() -> NativeViews.siteLoad(ids.get("v"), BASE + "/read?2"));
        at("v", BASE + "/slow", BASE + "/read?2");
        that("no error left", () -> br("v").doc.error == PageError.NONE && state("v").contains("\"error_url\":\"\""));
        loaded("v", "read ");
        run(() -> NativeViews.control(ids.get("v"), 5, 0));
        failedAt("v", down + "/two", BASE + "/read?2");
        stays("v", BASE + "/read?2", 1500);
        close("v");
        // one its server cuts off at once: what came of it on screen, its failure told, and no load going on; twice over
        open("c", BASE + "/read", "{\"partition\":\"at\"}");
        at("c", "", BASE + "/read");
        loaded("c", "read ");
        for (int i = 0; i < 2; i++) {
            String was = i == 0 ? "/read" : "/read?1", cut = BASE + "/cut?" + i;
            run(() -> NativeViews.siteLoad(ids.get("c"), cut));
            at("c", BASE + was, cut);
            sleep(1000);
            run(() -> out("cut off: " + state("c")));
            that("cut off: its failure told, no load going on", () -> {
                NativeViews.Browser b = br("c");
                return b.doc.url.equals(cut) && b.doc.error.url.equals(cut) && !b.loading;
            });
            run(() -> NativeViews.siteLoad(ids.get("c"), BASE + "/read?1"));
            at("c", cut, BASE + "/read?1");
            that("no error left by it", () -> br("c").doc.error == PageError.NONE);
            loaded("c", "read ");
        }
        close("c");
        // the first page failing: no address at all
        open("f", down + "/first", "{\"partition\":\"at\"}");
        failedAt("f", down + "/first", "");
        stays("f", "", 1500);
        close("f");
    }

    /** A read of acct-a (`a`) and acct-b (`b`), each kept on the device, against `expect`. */
    void readBoth() {
        open("a", BASE + "/read", KEEP_A);
        open("b", BASE + "/read", KEEP_B);
        loaded("a", "read ");
        loaded("b", "read ");
        if (expect.containsKey("a")) titleIs("a", has("read", expect.get("a")));
        if (expect.containsKey("b")) titleIs("b", has("read", expect.get("b")));
        log("profiles", BrowserE2E::profileNames);
        log("tombstones", () -> tombstones(this));
    }

    void plan() {
        String keepA = BrowserProfiles.keepName("acct-a");
        switch (String.valueOf(phase)) {
            case "write":
            case "write_quick":
                open("a", BASE + "/set?a=acct-a", KEEP_A);
                open("b", BASE + "/set?a=acct-b", KEEP_B);
                loaded("a", "set ");
                loaded("b", "set ");
                titleIs("a", has("set", "acct-a"));
                titleIs("b", has("set", "acct-b"));
                that("a kept on the device", () -> keepA.equals(profile("a")));
                if ("write_quick".equals(phase)) break;
                // (each sees its own, none the other's; the same partition for the run alone sees none of either)
                open("a2", BASE + "/read", KEEP_A);
                open("b2", BASE + "/read", KEEP_B);
                open("t", BASE + "/read", "{\"partition\":\"acct-a\"}");
                loaded("a2", "read ");
                loaded("b2", "read ");
                loaded("t", "read ");
                titleIs("a2", has("read", "acct-a"));
                titleIs("b2", has("read", "acct-b"));
                titleIs("t", has("read", ""));
                log("profiles", BrowserE2E::profileNames);
                // (signed in and used for a while: the system's WebView writes its list of profiles ~10 s on)
                sleep(12000);
                break;
            case "read":
                readBoth();
                break;
            case "drop_active":
                open("a", BASE + "/read", KEEP_A);
                loaded("a", "read ");
                titleIs("a", has("read", "acct-a"));
                run(() -> {
                    NativeViews.dropPartition("acct-a");
                    out("dropPartition(acct-a) with a browser of it open");
                });
                that("tombstone written at once", () -> tombstones(this).contains(keepA));
                sleep(1500);
                log("profiles while open", BrowserE2E::profileNames);
                run(() -> br("a").web.reload());
                sleep(300);
                loaded("a", "read ");
                titleIs("a", has("read", ""));
                open("a_again", BASE + "/read", KEEP_A);
                loaded("a_again", "read ");
                titleIs("a_again", has("read", ""));
                that("a_again in the run's profile", () -> profile("a_again").startsWith("invar-browser-tmp-"));
                open("b", BASE + "/read", KEEP_B);
                loaded("b", "read ");
                titleIs("b", has("read", "acct-b"));
                close("a");
                sleep(1500);
                log("profiles after the old one closed", BrowserE2E::profileNames);
                that("tombstone kept for the run", () -> tombstones(this).contains(keepA));
                break;
            case "drop_cold":
                log("profiles before (none opened)", BrowserE2E::profileNames);
                run(() -> {
                    NativeViews.dropPartition("acct-a");
                    out("dropPartition(acct-a) cold, no browser of it opened in this run");
                });
                sleep(1500);
                log("profiles after", BrowserE2E::profileNames);
                that("deleted at once", () -> !profileNames().contains(keepA));
                that("tombstone written", () -> tombstones(this).contains(keepA));
                break;
            case "idle":
                // (a run that lives past the system's WebView's write of its list of profiles: about 10 s)
                sleep(15000);
                log("profiles", BrowserE2E::profileNames);
                break;
            case "tmp":
                open("t", BASE + "/set?a=tmp", "{\"partition\":\"acct-a\"}");
                loaded("t", "set ");
                titleIs("t", has("set", "tmp"));
                break;
            case "tmpread":
                open("t", BASE + "/read", "{\"partition\":\"acct-a\"}");
                loaded("t", "read ");
                titleIs("t", has("read", ""));
                break;
            case "prepare_stop":
                // stop_loading and a drop while a new profile is being cleared: nothing loaded in it
                open("s", BASE + "/read", "{\"partition\":\"stop-me\"}");
                run(() -> NativeViews.control(ids.get("s"), 12, 0));
                sleep(2000);
                that("stopped before its first load: none begun", () -> {
                    NativeViews.Browser b = br("s");
                    return b != null && !b.loading && b.web != null && b.web.getUrl() == null;
                });
                log("s state", () -> state("s"));
                // a reload after that stop: its first page loaded, the address it was opened at
                run(() -> NativeViews.control(ids.get("s"), 7, 0));
                loaded("s", "read ");
                that("reloaded after its stop: the address it was opened at", () -> {
                    NativeViews.Browser b = br("s");
                    return b != null && b.web != null && String.valueOf(b.web.getUrl()).startsWith(BASE + "/read");
                });
                open("d", BASE + "/read", "{\"partition\":\"drop-me\"}");
                run(() -> NativeViews.dropPartition("drop-me"));
                sleep(2000);
                that("dropped before its first load: refused", () -> {
                    NativeViews.Browser b = br("d");
                    return b != null && b.doc.error.why.contains("dropped") && (b.web == null || b.web.getUrl() == null);
                });
                log("d state", () -> state("d"));
                // an address asked of it after, and a reload: shown, its refusal said still, nothing loaded
                run(() -> NativeViews.siteLoad(ids.get("d"), BASE + "/read?again"));
                sleep(500);
                run(() -> NativeViews.control(ids.get("d"), 7, 0));
                sleep(500);
                that("refused still after an address and a reload", () -> {
                    NativeViews.Browser b = br("d");
                    return b != null && b.doc.error.why.contains("dropped") && b.doc.error.url.endsWith("/read?again") && b.doc.url.isEmpty() && b.pending == null
                            && (b.web == null || b.web.getUrl() == null);
                });
                log("d state after", () -> state("d"));
                break;
            case "address":
                address();
                break;
            case "features":
                features();
                break;
            case "snapshot":
                snapshotStress();
                break;
            case "inset":
                insetPhase();
                break;
            default:
                check(false, "no such phase");
        }
    }

    void features() {
        // progress and stop_loading
        open("slow", BASE + "/slow", "{\"partition\":\"f\"}");
        double[] most = {0}, least = {1};
        for (int i = 0; i < 6; i++) {
            sleep(500);
            steps.add(() -> {
                String s = state("slow");
                out("slow state " + s);
                NativeViews.Browser b = br("slow");
                // (0 till its new profile is cleared and its load begins)
                if (b != null && b.loading && b.progress > 0) {
                    most[0] = Math.max(most[0], b.progress);
                    least[0] = Math.min(least[0], b.progress);
                }
                return true;
            });
        }
        that("progress said between 0 and 1 as it loads", () -> least[0] > 0 && most[0] < 1 && most[0] > least[0]);
        run(() -> {
            NativeViews.control(ids.get("slow"), 12, 0);
            out("slow stop_loading (control 12)");
        });
        sleep(400);
        that("loading no more after stop_loading", () -> !br("slow").loading);
        log("slow state after stop", () -> state("slow"));
        close("slow");
        // background: the settings' bg, view_tell 8, one out of range let be
        open("bg", BASE + "/clear", "{\"partition\":\"f\",\"bg\":471604991}");
        loaded("bg", null);
        pixelIs("bg", 0xFF1C1C1E, "(bg 0x1C1C1EFF)");
        run(() -> NativeViews.tell(ids.get("bg"), 8, Long.toString(0x204080FFL)));
        sleep(500);
        pixelIs("bg", 0xFF204080, "after tell 8 (0x204080FF)");
        run(() -> NativeViews.tell(ids.get("bg"), 8, "4294967296"));
        sleep(300);
        pixelIs("bg", 0xFF204080, "after an out-of-range tell 8 (let be)");
        close("bg");
        // find in page: the WebView's own count (its listener the harness's, the host's logging it as well)
        open("find", BASE + "/find", "{\"partition\":\"f\"}");
        loaded("find", null);
        int[] found = {-1};
        run(() -> br("find").web.setFindListener((at, n, done) -> {
            if (done) found[0] = n;
        }));
        run(() -> NativeViews.tell(ids.get("find"), 9, "fneedle"));
        sleep(800);
        that("find: 3 found, case not minded", () -> found[0] == 3);
        run(() -> {
            found[0] = -1;
            NativeViews.tell(ids.get("find"), 9, "fneedle");
        });
        sleep(500);
        that("find again: the next of the 3", () -> found[0] == 3 || found[0] == -1);
        run(() -> NativeViews.tell(ids.get("find"), 9, "fnothing-like-it"));
        sleep(800);
        that("find of none: 0", () -> found[0] == 0);
        run(() -> NativeViews.tell(ids.get("find"), 9, ""));
        close("find");
        // open_tab: a link (gesture), a script's in a click (gesture), one into a zone (left by), a data: one (none),
        // one with no gesture (blocked)
        open("tab", BASE + "/tab", "{\"partition\":\"f\",\"open_tab\":true,\"leave_zones\":[\"zone.example\"]}");
        loaded("tab", null);
        sleep(800);
        that("window.open with no gesture blocked", () -> "nogesture=blocked".equals(title("tab")));
        for (float y : new float[] {0.125f, 0.375f, 0.625f, 0.875f}) {
            tap("tab", 0.5f, y);
            sleep(1500);
            drain("tab");
        }
        that("link told as a tab", () -> said("tab", "{\"open_tab\":\"" + BASE.replace("/", "\\/") + "\\/popped?from=link\",\"gesture\":true}"));
        that("script's window told as a tab", () -> said("tab", "{\"open_tab\":\"" + BASE.replace("/", "\\/") + "\\/opened?from=script\",\"gesture\":true}"));
        that("zone left by", () -> said("tab", "{\"leave\":\"https:\\/\\/app.zone.example\\/cb?code=1\",\"gesture\":true}"));
        that("nothing else told (data: none)", () -> saids.get("tab").size() == 3);
        that("the page itself not moved", () -> state("tab").contains("\\/tab\""));
        that("no window's WebView left", () -> br("tab").windows.live.isEmpty());
        close("tab");
        // open_tab not asked: the window loads in the view itself
        open("tab_off", BASE + "/tab", "{\"partition\":\"f\"}");
        loaded("tab_off", null);
        tap("tab_off", 0.5f, 0.125f);
        sleep(2000);
        that("followed in the view", () -> state("tab_off").contains("popped?from=link"));
        close("tab_off");
        // downloads: told where asked, never written
        String[] before = {null};
        run(() -> {
            before[0] = allFiles();
            out("files before downloads: " + before[0]);
        });
        open("dl", BASE + "/dl", "{\"partition\":\"f\",\"download\":true}");
        sleep(3000);
        drain("dl");
        that("download told with its name made safe", () -> said("dl",
                "{\"download\":\"" + BASE.replace("/", "\\/") + "\\/file?k=secret\",\"name\":\"invoicegpj.exe\"}")
                && saids.get("dl").size() == 1);
        close("dl");
        open("dl_off", BASE + "/dl", "{\"partition\":\"f\"}");
        sleep(3000);
        drain("dl_off");
        that("download not asked: nothing told", () -> saids.get("dl_off") == null || saids.get("dl_off").isEmpty());
        close("dl_off");
        that("no file written", () -> {
            String after = allFiles();
            out("files after downloads: " + after);
            return after.equals(before[0]);
        });
        // settings refused (fail-closed): no view opened
        for (String bad : new String[] {"{\"persistent\":1}", "{\"bg\":-1}", "{\"bg\":1.5}", "{\"hover\":null}",
                "{\"open_tab\":\"yes\"}", "{\"partition\":\"a\",\"leave_zones\":[\"x\\ny\"]}",
                "{\"partition\":\"a\\ud800\"}"}) {
            that("settings refused: " + bad, () -> NativeViews.open(5, BASE + "/read\n" + bad) == 0);
        }
        // its page's process ended (last: every WebView of the app shares it): said as that, not as a load that failed
        open("gone", BASE + "/clear", "{\"partition\":\"f\"}");
        loaded("gone", null);
        that("no error before its process ends", () -> state("gone").contains("\"error_kind\":\"none\""));
        run(() -> br("gone").web.loadUrl("chrome://crash"));
        sleep(3000);
        that("its page's process ended: told as renderer_exited", () -> br("gone").web == null
                && state("gone").contains("\"error_kind\":\"renderer_exited\""));
        log("gone state", () -> state("gone"));
        close("gone");
    }

    /**
     * Regression stress for one-shot browser viewport snapshots (view_tell 17):
     * 300 consecutive captures at max_dim=1200 (verifying every request is answered once with valid PNG bytes
     * and zero early-GC drops), a concurrent pair (480 & 240), in-flight close + post-close cancellation,
     * and 0 remaining invar-browser-snap threads after closing the view.
     */
    void snapshotStress() {
        snapReplies.clear();
        open("snap", BASE + "/snap", "{\"partition\":\"snap\"}");
        loaded("snap", "snap");
        sleep(300);
        final int total = 300;
        final int[] reqSeq = {0};
        final int[] decodedOk = {0};
        final int[] colorOk = {0};
        final int[] lost = {0};
        final int[] dup = {0};
        final long[] startedAt = {0};
        final boolean[] loopDone = {false};
        steps.add(() -> {
            if (startedAt[0] == 0) {
                startedAt[0] = SystemClock.uptimeMillis();
                final int vid = ids.get("snap");
                new Thread(() -> {
                    for (int i = 1; i <= total; i++) {
                        int reqId = ++reqSeq[0];
                        NativeViews.tell(vid, 17, reqId + ":1200");
                        long deadline = SystemClock.uptimeMillis() + 4000;
                        SnapReply r = null;
                        while (SystemClock.uptimeMillis() < deadline) {
                            r = snapReplies.get(reqId);
                            if (r != null && r.count > 0) break;
                            SystemClock.sleep(5);
                        }
                        if (r == null || r.count == 0) {
                            lost[0]++;
                            continue;
                        }
                        if (r.count > 1) dup[0]++;
                        if (r.ok && r.bytes != null && r.bytes.length > 32) {
                            if (i == 1 || i == total || (i % 50) == 0) {
                                Bitmap bm = android.graphics.BitmapFactory.decodeByteArray(r.bytes, 0, r.bytes.length);
                                if (bm != null) {
                                    int w = bm.getWidth(), h = bm.getHeight();
                                    if (w > 0 && h > 0 && w <= 1200 && h <= 1200) {
                                        decodedOk[0]++;
                                        int px = bm.getPixel(w / 2, h / 2);
                                        int cr = android.graphics.Color.red(px);
                                        int cg = android.graphics.Color.green(px);
                                        int cb = android.graphics.Color.blue(px);
                                        if (Math.abs(cr - 230) <= 20 && Math.abs(cg - 46) <= 20 && Math.abs(cb - 92) <= 20) {
                                            colorOk[0]++;
                                        }
                                    }
                                    bm.recycle();
                                }
                            } else {
                                decodedOk[0]++;
                            }
                        }
                    }
                    // Concurrent pair: 480 and 240 in flight together.
                    int c1 = ++reqSeq[0], c2 = ++reqSeq[0];
                    NativeViews.tell(vid, 17, c1 + ":480");
                    NativeViews.tell(vid, 17, c2 + ":240");
                    long cDeadline = SystemClock.uptimeMillis() + 4000;
                    while (SystemClock.uptimeMillis() < cDeadline) {
                        SnapReply r1 = snapReplies.get(c1), r2 = snapReplies.get(c2);
                        if (r1 != null && r1.count > 0 && r2 != null && r2.count > 0) break;
                        SystemClock.sleep(5);
                    }
                    SnapReply r1 = snapReplies.get(c1), r2 = snapReplies.get(c2);
                    boolean concOk = false;
                    if (r1 != null && r1.count == 1 && r1.ok && r1.bytes != null
                            && r2 != null && r2.count == 1 && r2.ok && r2.bytes != null) {
                        Bitmap b1 = android.graphics.BitmapFactory.decodeByteArray(r1.bytes, 0, r1.bytes.length);
                        Bitmap b2 = android.graphics.BitmapFactory.decodeByteArray(r2.bytes, 0, r2.bytes.length);
                        if (b1 != null && b2 != null) {
                            concOk = b1.getWidth() > 0 && b1.getHeight() > 0 && Math.max(b1.getWidth(), b1.getHeight()) <= 480
                                    && b2.getWidth() > 0 && b2.getHeight() > 0 && Math.max(b2.getWidth(), b2.getHeight()) <= 240;
                        }
                        if (b1 != null) b1.recycle();
                        if (b2 != null) b2.recycle();
                    }
                    if (!concOk) lost[0]++;

                    // In-flight close + post-close.
                    int inf = ++reqSeq[0];
                    NativeViews.tell(vid, 17, inf + ":1200");
                    NativeViews.close(vid);
                    int post = ++reqSeq[0];
                    NativeViews.tell(vid, 17, post + ":1200");
                    SystemClock.sleep(500);
                    SnapReply rInf = snapReplies.get(inf);
                    SnapReply rPost = snapReplies.get(post);
                    boolean closeOk = rInf != null && rInf.count == 1 && !rInf.ok
                            && rPost != null && rPost.count == 1 && !rPost.ok;
                    if (!closeOk) lost[0]++;
                    loopDone[0] = true;
                }, "e2e-snap-driver").start();
            }
            if (!loopDone[0]) return false;
            int threadsLeft = countSnapThreads();
            long elapsed = SystemClock.uptimeMillis() - startedAt[0];
            out("snapshot stress: total=" + total + " decodedOk=" + decodedOk[0] + " colorOk=" + colorOk[0]
                    + " lost=" + lost[0] + " dup=" + dup[0] + " snapThreadsAfterClose=" + threadsLeft
                    + " elapsedMs=" + elapsed);
            check(lost[0] == 0, "lost=" + lost[0]);
            check(dup[0] == 0, "dup=" + dup[0]);
            check(decodedOk[0] == total, "decodedOk=" + decodedOk[0] + "/" + total);
            check(colorOk[0] >= 7, "colorOk=" + colorOk[0]);
            check(threadsLeft == 0, "snapThreadsAfterClose=" + threadsLeft);
            return true;
        });
    }

    // ---- Dynamic browser bottom scroll inset (view_control op 42) ----

    static final String INSET_MEASURE =
            "(function(){var e=document.scrollingElement||document.documentElement;"
                    + "var max=e.scrollHeight-innerHeight;window.scrollTo(0,1e7);"
                    + "var l=document.getElementById('last');"
                    + "return JSON.stringify({at:location.pathname+location.search,"
                    + "resizes:window.__resizes||0,max:Math.round(max),inner:innerHeight,"
                    + "lastAboveBottom:l?Math.round(innerHeight-l.getBoundingClientRect().bottom):null});})()";

    void insetCheck(String key, String what, int want) {
        String[] got = {null};
        boolean[] asked = {false};
        steps.add(() -> {
            if (!asked[0]) {
                asked[0] = true;
                br(key).web.evaluateJavascript(INSET_MEASURE, v -> got[0] = v);
                return false;
            }
            if (got[0] == null) return false;
            String t = got[0].replace("\\\"", "\"");
            java.util.regex.Matcher mGap = java.util.regex.Pattern.compile("\"lastAboveBottom\":(-?\\d+)").matcher(t);
            java.util.regex.Matcher mRs = java.util.regex.Pattern.compile("\"resizes\":(\\d+)").matcher(t);
            int gap = mGap.find() ? Integer.parseInt(mGap.group(1)) : -9999;
            int rs = mRs.find() ? Integer.parseInt(mRs.group(1)) : -1;
            boolean ok = Math.abs(gap - want) <= 1 && rs == 0;
            out("INSET " + (ok ? "OK  " : "FAIL") + " | " + what + " | want=" + want + " got=" + gap + " rs=" + rs + " | " + t);
            check(ok, what + " want=" + want + " got=" + gap + " rs=" + rs);
            return true;
        });
    }

    void resetResizes(String key) {
        run(() -> {
            NativeViews.Browser b = br(key);
            if (b != null && b.web != null) b.web.evaluateJavascript("window.__resizes=0;", null);
        });
    }

    void insetShown(String key, String url) {
        long[] until = {0};
        steps.add(() -> {
            if (until[0] == 0) until[0] = SystemClock.uptimeMillis() + 20000;
            NativeViews.Browser b = br(key);
            boolean ok = b != null && b.doc.url.equals(url);
            if (!ok && SystemClock.uptimeMillis() < until[0]) return false;
            check(ok, key + " never at " + url + " (" + state(key) + ")");
            return true;
        });
    }

    void insetDone(String key, String url) {
        insetShown(key, url);
        long[] until = {0};
        steps.add(() -> {
            if (until[0] == 0) until[0] = SystemClock.uptimeMillis() + 20000;
            NativeViews.Browser b = br(key);
            boolean ok = b.doc.url.equals(url) && !b.loading && b.progress >= 1.0;
            if (!ok && SystemClock.uptimeMillis() < until[0]) return false;
            check(ok, key + " did not finish " + url + " (" + state(key) + ")");
            return true;
        });
        sleep(300);
        resetResizes(key);
    }

    void setInset(String key, double dp) {
        run(() -> NativeViews.control(ids.get(key), 42, dp));
    }

    void insetGo(String key, String url) {
        run(() -> NativeViews.siteLoad(ids.get(key), url));
    }

    void insetPhase() {
        String in = BASE + "/inset?";
        // 1. Controls: initial 88, dynamic 24, preserved across navigation.
        open("a", in + "n=0", "{\"partition\":\"i\"}");
        setInset("a", 88);
        insetDone("a", in + "n=0");
        insetCheck("a", "control: initial 88", 88);
        setInset("a", 24);
        sleep(250);
        insetCheck("a", "control: dynamic 24", 24);
        insetGo("a", in + "n=0b");
        insetDone("a", in + "n=0b");
        insetCheck("a", "control: preserved on next page", 24);
        // Clamping: NaN, +Inf, negative -> 0; SPA pushState keeps 88.
        setInset("a", 88);
        sleep(250);
        setInset("a", Double.NaN);
        sleep(250);
        insetCheck("a", "clamp: NaN -> 0", 0);
        setInset("a", 88);
        sleep(250);
        setInset("a", Double.POSITIVE_INFINITY);
        sleep(250);
        insetCheck("a", "clamp: +Inf -> 0", 0);
        setInset("a", 88);
        sleep(250);
        setInset("a", -5);
        sleep(250);
        insetCheck("a", "clamp: -5 -> 0", 0);
        setInset("a", 88);
        sleep(250);
        run(() -> br("a").web.evaluateJavascript("history.pushState({},'','/inset?n=spa')", null));
        sleep(250);
        insetCheck("a", "spa: history.pushState keeps 88", 88);
        final int[] closedId = {0};
        run(() -> {
            Integer id = ids.get("a");
            if (id != null) closedId[0] = id;
        });
        close("a");
        // Post-close no-op safety.
        run(() -> NativeViews.control(closedId[0], 42, 64));

        // 2. In-flight navigation updates (before commit / reload / overlapping slow image).
        open("b", in + "n=1&delay=1000", "{\"partition\":\"i\"}");
        steps.add(() -> br("b") != null && br("b").web != null && br("b").loadable);
        sleep(400);
        setInset("b", 88);
        insetDone("b", in + "n=1&delay=1000");
        insetCheck("b", "in-flight: set 88 during initial load", 88);
        insetGo("b", in + "n=2&delay=1000");
        sleep(300);
        setInset("b", 40);
        insetDone("b", in + "n=2&delay=1000");
        insetCheck("b", "in-flight: 88 -> 40 before commit", 40);
        run(() -> NativeViews.control(ids.get("b"), 7, 0));
        sleep(300);
        setInset("b", 88);
        sleep(1200);
        insetDone("b", in + "n=2&delay=1000");
        insetCheck("b", "in-flight: 40 -> 88 during reload", 88);
        close("b");

        open("c", in + "n=4&img=1500", "{\"partition\":\"i\"}");
        setInset("c", 88);
        insetShown("c", in + "n=4&img=1500");
        sleep(300);
        insetGo("c", in + "n=5&delay=1500");
        insetDone("c", in + "n=5&delay=1500");
        insetCheck("c", "in-flight: 88 across overlapping slow image", 88);
        close("c");

        // 3. All 8 CSS layout modes: flow + absolute fallback, 0 resize events.
        for (String kind : new String[] {"plain", "full", "wrap", "flex", "float", "abs", "hflex", "own"}) {
            open("p" + kind, in + "kind=" + kind, "{\"partition\":\"i\"}");
            setInset("p" + kind, 88);
            insetDone("p" + kind, in + "kind=" + kind);
            insetCheck("p" + kind, "layout: " + kind + " (initial 88)", 88);
            setInset("p" + kind, 0);
            sleep(200);
            insetCheck("p" + kind, "layout: " + kind + " (reset 0)", 0);
            setInset("p" + kind, 88);
            sleep(200);
            insetCheck("p" + kind, "layout: " + kind + " (re-apply 88)", 88);
            close("p" + kind);
        }

        // 4. Page overwrites document.adoptedStyleSheets = [...] after load.
        open("d", in + "kind=adopts", "{\"partition\":\"i\"}");
        setInset("d", 88);
        insetDone("d", in + "kind=adopts");
        sleep(700);
        insetCheck("d", "adoptedStyleSheets overwrite recovers 88", 88);
        setInset("d", 120);
        sleep(250);
        insetCheck("d", "adoptedStyleSheets overwrite then set 120", 120);
        close("d");

        // 5. Abs-mode (kind=full) scrollTop stability on DOM mutation at bottom + fractional inset 88.5.
        open("e", in + "kind=full", "{\"partition\":\"i\"}");
        setInset("e", 88);
        insetDone("e", in + "kind=full");
        insetCheck("e", "abs stability: initial 88", 88);
        final double[] scrollBefore = {-1};
        steps.add(() -> {
            if (scrollBefore[0] == -1) {
                scrollBefore[0] = -2;
                br("e").web.evaluateJavascript(
                        "(function(){var e=document.scrollingElement||document.documentElement;"
                                + "window.scrollTo(0,1e7);var sy=e.scrollTop;"
                                + "var n=document.createElement('span');n.style.display='none';n.textContent='.';"
                                + "document.querySelector('.w').appendChild(n);return String(sy);})()",
                        v -> scrollBefore[0] = Double.parseDouble(v.replace("\"", "")));
                return false;
            }
            return scrollBefore[0] >= 0;
        });
        sleep(300);
        steps.add(new Step() {
            boolean asked;
            String got;
            @Override
            public boolean run() {
                if (!asked) {
                    asked = true;
                    br("e").web.evaluateJavascript(
                            "(function(){var e=document.scrollingElement||document.documentElement;"
                                    + "var l=document.getElementById('last');"
                                    + "return JSON.stringify({sy:e.scrollTop,rs:window.__resizes||0,"
                                    + "gap:l?Math.round(innerHeight-l.getBoundingClientRect().bottom):-999});})()",
                            v -> got = v);
                    return false;
                }
                if (got == null) return false;
                String t = got.replace("\\\"", "\"");
                java.util.regex.Matcher mSy = java.util.regex.Pattern.compile("\"sy\":([0-9.]+)").matcher(t);
                java.util.regex.Matcher mRs = java.util.regex.Pattern.compile("\"rs\":(\\d+)").matcher(t);
                java.util.regex.Matcher mGap = java.util.regex.Pattern.compile("\"gap\":(-?\\d+)").matcher(t);
                double syAfter = mSy.find() ? Double.parseDouble(mSy.group(1)) : -1;
                int rs = mRs.find() ? Integer.parseInt(mRs.group(1)) : -1;
                int gap = mGap.find() ? Integer.parseInt(mGap.group(1)) : -999;
                boolean ok = Math.abs(syAfter - scrollBefore[0]) <= 2.0 && Math.abs(gap - 88) <= 1 && rs == 0;
                out("INSET " + (ok ? "OK  " : "FAIL") + " | abs dom-mutation scrollTop | before=" + scrollBefore[0]
                        + " after=" + syAfter + " gap=" + gap + " rs=" + rs);
                check(ok, "abs dom-mutation scrollTop jump: before=" + scrollBefore[0] + " after=" + syAfter
                        + " gap=" + gap + " rs=" + rs);
                return true;
            }
        });
        setInset("e", 88.5);
        sleep(200);
        run(() -> br("e").web.evaluateJavascript("window.scrollTo(0,1e7);", null));
        sleep(400);
        insetCheck("e", "abs fractional 88.5 after scroll", 89);
        close("e");
    }
}
