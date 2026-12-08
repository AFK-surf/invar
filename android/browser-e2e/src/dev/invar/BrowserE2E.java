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
 * End-to-end harness: drives NativeViews exactly as android_host.c does (open kind 5 with its settings, place,
 * control, tell, siteNext, siteState, dropPartition, close) against a loopback HTTP server, one phase a process.
 */
public class BrowserE2E extends Activity {
    static final String BASE = "http://10.0.2.2:8765";
    FrameLayout root;
    String phase;
    final java.util.ArrayDeque<Step> steps = new java.util.ArrayDeque<>();
    boolean started;

    interface Step {
        /** Done (go on to the next step) or not yet (asked again 200 ms on). */
        boolean run();
    }

    static void out(String s) {
        Log.i("E2E", s);
    }

    @Override
    protected void onCreate(Bundle b) {
        super.onCreate(b);
        phase = getIntent().getStringExtra("phase");
        root = new FrameLayout(this);
        setContentView(root);
        NativeViews.layer = root;
        Host.view = new MBView(this);
        String before = androidx.webkit.WebViewFeature.isFeatureSupported(androidx.webkit.WebViewFeature.MULTI_PROFILE)
                ? profileNames() : "(no MULTI_PROFILE)";
        out("phase " + phase + " start; WebView " + android.webkit.WebView.getCurrentWebViewPackage().versionName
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
        long t0 = SystemClock.uptimeMillis();
        while (!steps.isEmpty()) {
            Step s = steps.peek();
            boolean done;
            try {
                done = s.run();
            } catch (Throwable e) {
                out("FAIL step threw " + e);
                done = true;
            }
            if (!done) break;
            steps.poll();
        }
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

    // ---- helpers over NativeViews' static entry points (what android_host.c calls) ----

    final java.util.HashMap<String, Integer> ids = new java.util.HashMap<>();

    void open(String key, String url, String json) {
        steps.add(() -> {
            int id = NativeViews.open(5, url + (json == null ? "" : "\n" + json));
            ids.put(key, id);
            out(key + " open id=" + id + " settings=" + json);
            if (id != 0) {
                float w = root.getWidth() / Host.view.density, h = root.getHeight() / Host.view.density;
                NativeViews.place(id, 0, 0, w, h, 0, 0, w, h, 0, 0, 0, 0, true);
            }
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

    /** Waits for its page to load (loading false, title not empty), then logs its state and profile. */
    void loaded(String key, long ms) {
        long[] until = {0};
        steps.add(() -> {
            if (until[0] == 0) until[0] = SystemClock.uptimeMillis() + ms;
            NativeViews.Browser b = br(key);
            boolean ok = b != null && b.web != null && !b.loading && !b.title.isEmpty() && b.progress >= 1.0;
            if (!ok && SystemClock.uptimeMillis() < until[0]) return false;
            out(key + " state " + state(key) + " profile=" + (b == null ? null : b.profile) + (ok ? "" : " (TIMEOUT)"));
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

    void drain(String key) {
        steps.add(() -> {
            Integer id = ids.get(key);
            if (id == null) return true;
            for (String m; (m = NativeViews.siteNext(id)) != null && !m.isEmpty(); ) out(key + " said " + m);
            return true;
        });
    }

    void tap(String key, float fx, float fy) {
        steps.add(() -> {
            NativeViews.Browser b = br(key);
            WebView w = b == null ? null : b.web;
            if (w == null) return true;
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

    String centrePixel(String key) {
        NativeViews.Browser b = br(key);
        WebView w = b == null ? null : b.web;
        if (w == null || w.getWidth() == 0) return "none";
        Bitmap bm = Bitmap.createBitmap(w.getWidth(), w.getHeight(), Bitmap.Config.ARGB_8888);
        w.draw(new Canvas(bm));
        int p = bm.getPixel(w.getWidth() / 2, w.getHeight() / 2);
        return String.format("#%08X (ARGB)", p);
    }

    static String files(java.io.File d) {
        StringBuilder s = new StringBuilder();
        walk(d, s);
        return s.length() == 0 ? "(none)" : s.toString();
    }

    static void walk(java.io.File f, StringBuilder s) {
        java.io.File[] k = f.listFiles();
        if (k == null) return;
        for (java.io.File c : k) {
            if (c.isDirectory()) walk(c, s);
            else if (!c.getPath().contains("/app_webview") && !c.getPath().contains("/shared_prefs")
                    && !c.getPath().contains("/cache/WebView"))
                s.append(c.getPath()).append(" ");
        }
    }

    static final String KEEP_A = "{\"partition\":\"acct-a\",\"persistent\":true}";
    static final String KEEP_B = "{\"partition\":\"acct-b\",\"persistent\":true}";

    void plan() {
        switch (String.valueOf(phase)) {
            case "write_quick":
                // (killed within seconds of its profiles' first making: before the system's WebView writes them down)
                open("a", BASE + "/set?a=acct-a", KEEP_A);
                open("b", BASE + "/set?a=acct-b", KEEP_B);
                loaded("a", 20000);
                loaded("b", 20000);
                break;
            case "write":
                open("a", BASE + "/set?a=acct-a", KEEP_A);
                open("b", BASE + "/set?a=acct-b", KEEP_B);
                loaded("a", 20000);
                loaded("b", 20000);
                open("a2", BASE + "/read", KEEP_A);
                open("b2", BASE + "/read", KEEP_B);
                open("t", BASE + "/read", "{\"partition\":\"acct-a\"}");
                loaded("a2", 20000);
                loaded("b2", 20000);
                loaded("t", 20000);
                log("profiles", BrowserE2E::profileNames);
                // (signed in and used for a while: the system's WebView writes its list of profiles ~10 s on)
                sleep(12000);
                break;
            case "read":
                open("a", BASE + "/read", KEEP_A);
                open("b", BASE + "/read", KEEP_B);
                loaded("a", 20000);
                loaded("b", 20000);
                log("profiles", BrowserE2E::profileNames);
                log("tombstones", () -> tombstones(this));
                break;
            case "drop_active":
                open("a", BASE + "/read", KEEP_A);
                loaded("a", 20000);
                log("profiles before drop", BrowserE2E::profileNames);
                steps.add(() -> {
                    NativeViews.dropPartition("acct-a");
                    out("dropPartition(acct-a) with a browser of it open");
                    return true;
                });
                sleep(1500);
                log("tombstones while open", () -> tombstones(this));
                log("profiles while open", BrowserE2E::profileNames);
                steps.add(() -> {
                    br("a").web.reload();
                    return true;
                });
                sleep(300);
                loaded("a", 20000);
                open("a_again", BASE + "/read", KEEP_A);
                loaded("a_again", 20000);
                open("b", BASE + "/read", KEEP_B);
                loaded("b", 20000);
                close("a");
                sleep(1500);
                log("profiles after the old one closed", BrowserE2E::profileNames);
                log("tombstones after the old one closed", () -> tombstones(this));
                break;
            case "drop_cold":
                log("profiles before (none opened)", BrowserE2E::profileNames);
                steps.add(() -> {
                    NativeViews.dropPartition("acct-a");
                    out("dropPartition(acct-a) cold, no browser of it opened in this run");
                    return true;
                });
                sleep(1500);
                log("profiles after", BrowserE2E::profileNames);
                log("tombstones after", () -> tombstones(this));
                break;
            case "features":
                // progress and stop_loading
                open("slow", BASE + "/slow", "{\"partition\":\"f\",\"bg\":471604991}");
                for (int i = 0; i < 6; i++) {
                    sleep(500);
                    log("slow state", () -> state("slow"));
                }
                steps.add(() -> {
                    NativeViews.control(ids.get("slow"), 12, 0);
                    out("slow stop_loading (control 12)");
                    return true;
                });
                sleep(400);
                log("slow state after stop", () -> state("slow"));
                close("slow");
                // background: settings' bg, then tell 8
                open("bg", BASE + "/clear", "{\"partition\":\"f\",\"bg\":471604991}");
                loaded("bg", 20000);
                log("bg centre pixel (bg 0x1C1C1EFF)", () -> centrePixel("bg"));
                steps.add(() -> {
                    NativeViews.tell(ids.get("bg"), 8, Long.toString(0x204080FFL));
                    return true;
                });
                sleep(500);
                log("bg centre pixel after tell 8 (0x204080FF)", () -> centrePixel("bg"));
                steps.add(() -> {
                    NativeViews.tell(ids.get("bg"), 8, "4294967296");
                    return true;
                });
                sleep(300);
                log("bg centre pixel after out-of-range tell 8 (ignored)", () -> centrePixel("bg"));
                close("bg");
                // find in page
                open("find", BASE + "/find", "{\"partition\":\"f\"}");
                loaded("find", 20000);
                steps.add(() -> {
                    NativeViews.tell(ids.get("find"), 9, "fneedle");
                    return true;
                });
                sleep(800);
                steps.add(() -> {
                    NativeViews.tell(ids.get("find"), 9, "fneedle");
                    return true;
                });
                sleep(500);
                steps.add(() -> {
                    NativeViews.tell(ids.get("find"), 9, "fnothing-like-it");
                    return true;
                });
                sleep(800);
                steps.add(() -> {
                    NativeViews.tell(ids.get("find"), 9, "");
                    return true;
                });
                close("find");
                // open_tab: a link (gesture), a script's in a click (gesture), one with none (blocked)
                open("tab", BASE + "/tab", "{\"partition\":\"f\",\"open_tab\":true,\"leave_zones\":[\"zone.example\"]}");
                loaded("tab", 20000);
                sleep(800);
                drain("tab");
                log("tab state (nogesture title)", () -> state("tab"));
                for (float y : new float[] {0.125f, 0.375f, 0.625f, 0.875f}) {
                    tap("tab", 0.5f, y);
                    sleep(1500);
                    drain("tab");
                }
                log("tab state after", () -> state("tab"));
                log("tab transports left", () -> "" + br("tab").windows.live.size());
                close("tab");
                // open_tab not asked: the window loads in the view itself
                open("tab_off", BASE + "/tab", "{\"partition\":\"f\"}");
                loaded("tab_off", 20000);
                tap("tab_off", 0.5f, 0.125f);
                sleep(2000);
                drain("tab_off");
                log("tab_off state (followed in the view)", () -> state("tab_off"));
                close("tab_off");
                // downloads: told where asked, never written
                log("files before downloads", () -> files(getFilesDir().getParentFile()) + " | Download: "
                        + files(android.os.Environment.getExternalStoragePublicDirectory("Download")));
                open("dl", BASE + "/dl", "{\"partition\":\"f\",\"download\":true}");
                sleep(3000);
                drain("dl");
                log("dl state", () -> state("dl"));
                close("dl");
                open("dl_off", BASE + "/dl", "{\"partition\":\"f\"}");
                sleep(3000);
                drain("dl_off");
                log("dl_off state", () -> state("dl_off"));
                close("dl_off");
                log("files after downloads", () -> files(getFilesDir().getParentFile()) + " | Download: "
                        + files(android.os.Environment.getExternalStoragePublicDirectory("Download")));
                // settings refused (fail-closed): no view opened
                for (String bad : new String[] {"{\"persistent\":1}", "{\"bg\":-1}", "{\"bg\":1.5}", "{\"hover\":null}",
                        "{\"open_tab\":\"yes\"}", "{\"partition\":\"a\",\"leave_zones\":[\"x\\ny\"]}"}) {
                    steps.add(() -> {
                        out("refused settings " + bad + " -> id " + NativeViews.open(5, BASE + "/read\n" + bad));
                        return true;
                    });
                }
                break;
            case "tmp":
                open("t", BASE + "/set?a=tmp", "{\"partition\":\"acct-a\"}");
                loaded("t", 20000);
                log("profiles", BrowserE2E::profileNames);
                break;
            case "idle":
                // (a run that lives past the system's WebView's write of its list of profiles: about 10 s)
                sleep(15000);
                log("profiles", BrowserE2E::profileNames);
                break;
            case "tmpread":
                open("t", BASE + "/read", "{\"partition\":\"acct-a\"}");
                loaded("t", 20000);
                break;
            default:
                out("no such phase");
        }
    }
}
