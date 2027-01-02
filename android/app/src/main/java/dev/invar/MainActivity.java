package dev.invar;

import android.app.Activity;
import android.content.Intent;
import android.graphics.Color;
import android.graphics.Insets;
import android.os.Build;
import android.os.Bundle;
import android.window.BackEvent;
import android.window.OnBackAnimationCallback;
import android.window.OnBackInvokedCallback;
import android.window.OnBackInvokedDispatcher;
import android.system.ErrnoException;
import android.system.Os;
import android.view.RoundedCorner;
import android.view.WindowInsets;
import android.view.WindowInsetsAnimation;
import android.view.WindowInsetsController;
import android.widget.FrameLayout;

/** Hosts one MBView inside the system bars and above the keyboard. */
public class MainActivity extends Activity {
    /** Manifest {@code <meta-data>} key for semicolon-separated {@code K=V} default environment variables. */
    public static final String META_ENV = "dev.invar.env";
    /** Manifest {@code <meta-data>} boolean key enabling edge-to-edge layout under system bars. */
    public static final String META_EDGE = "dev.invar.edge";
    /** Manifest {@code <meta-data>} key for comma-separated light/dark page background hex colors. */
    public static final String META_GROUND = "dev.invar.ground";

    java.io.File keepCache;
    String keepLabel;
    /** When this activity was first made, in this process or in one before ({@link StartedWith#made}). */
    private long made;

    @Override
    protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        // this build's code in memory before the drawing thread comes to it (a build just installed has none of it)
        ReadAhead.start(this);
        Host.log("activity onCreate " + (saved != null ? "(restored)" : ""));
        // Resolve these before publishing the activity. Both lookups can touch storage.
        keepCache = getCacheDir();
        keepLabel = getApplicationInfo().loadLabel(getPackageManager()).toString();
        // a phone upright only (Folds.wantsPortraitLock), but while the app turns it for a film
        Host.holdUpright(this);
        Host.activity = this;
        Notices.init(this);
        // `--es env K=V;K2=V2`: environment variables for the app (as a desktop run has them: the core
        // demo's INVAR_AUTH_BEGIN, INVAR_CORE_DUMP…), set before it starts.
        // The test hooks (env, script, bench, shot_at) come in an intent any app on the device may send this exported
        // activity: taken on an emulator (made-up accounts; e2e/run.sh with E2E_APK), on a phone only by a debug build
        // the shell has opened them in (testHooks): a phone's app holds a real account, and another app's intent would
        // drive it (a script typing and sending) or turn on what writes down what it shows (INVAR_DRAW_LOG,
        // INVAR_TEXT_RECORD).
        boolean hooks = testHooks();
        Host.hooks = hooks;
        // The app's own defaults first (its manifest's <meta-data android:name="dev.invar.env" android:value="K=V;…">: a
        // build's settings, as the app's release says where its updates come from), the intent's over them.
        String defaults = null;
        try {
            android.content.pm.PackageInfo pi = getPackageManager().getPackageInfo(
                    getPackageName(), android.content.pm.PackageManager.GET_META_DATA);
            Updates.cacheVersionCode((int) pi.getLongVersionCode());
            Host.versionName = pi.versionName;
            Bundle meta = pi.applicationInfo != null ? pi.applicationInfo.metaData : null;
            if (meta != null) {
                defaults = meta.getString(META_ENV);
                // what shows under the system bars, light and dark (<meta-data android:name="dev.invar.ground"
                // android:value="#F5F3EF,#1B1C1F">: the app's page ground), else Invar's own
                // the app lays itself out round the system bars (<meta-data android:name="dev.invar.edge"
                // android:value="true">): its view under them, from the screen's top to its foot, `bars` said to it
                edge = meta.getBoolean(META_EDGE, false);
                String ground = meta.getString(META_GROUND);
                if (ground != null && ground.indexOf(',') > 0) {
                    try {
                        Host.groundLight = Color.parseColor(ground.substring(0, ground.indexOf(',')).trim());
                        Host.groundDark = Color.parseColor(ground.substring(ground.indexOf(',') + 1).trim());
                    } catch (IllegalArgumentException e) {
                        Host.log("dev.invar.ground " + ground + ": " + e);
                    }
                }
            }
        } catch (android.content.pm.PackageManager.NameNotFoundException e) {}
        String given = hooks ? getIntent().getStringExtra("env") : null;
        String env = defaults == null ? given : given == null ? defaults : defaults + ";" + given;
        if (env != null) {
            for (String kv : env.split(";")) {
                int eq = kv.indexOf('=');
                if (eq <= 0) continue;
                try {
                    Os.setenv(kv.substring(0, eq), kv.substring(eq + 1), true);
                } catch (ErrnoException e) {
                    Host.log("env " + kv.substring(0, eq) + ": " + e);  // (its name alone: a value may be a script)
                }
            }
        }
        // WarmUp touches Streams.h264Here() (triggering Streams.<clinit>), so start it after intent env vars are applied.
        WarmUp.start();
        Host.openLogFile(this);
        // INVAR_CLIPBOARD (INVAR_CLIPBOARD_REPEAT times): put on the clipboard as the app starts, for pasting in scripted
        // runs (adb can type but not copy)
        String clip = Env.get("INVAR_CLIPBOARD");
        if (clip != null && !clip.isEmpty()) {
            int times = 1;
            try { times = Integer.parseInt(Env.get("INVAR_CLIPBOARD_REPEAT")); } catch (Exception e) {}
            StringBuilder b = new StringBuilder();
            for (int i = 0; i < Math.max(1, times); i++) b.append(clip);
            ((android.content.ClipboardManager) getSystemService(CLIPBOARD_SERVICE))
                    .setPrimaryClip(android.content.ClipData.newPlainText("invar", b.toString()));
        }
        Host.script = hooks ? getIntent().getStringExtra("script") : null;
        // a run (scripted, driven, taped: the test hooks' intent) begins with no cookies in its sites
        if (Host.script != null || given != null) NativeViews.clearCookies();
        Host.bench = hooks ? getIntent().getIntExtra("bench", 0) : 0;
        // (shot_at MS, a moment on the run's clock; anything else is no moment: said, and no picture)
        Object shotArg = hooks && getIntent().getExtras() != null ? getIntent().getExtras().get("shot_at") : null;
        if (shotArg != null && !(shotArg instanceof Integer)) Host.log("SHOT FAIL: shot_at is a moment in ms (--ei), not " + shotArg);
        Host.shotAt = shotArg instanceof Integer ? (Integer) shotArg : -1;
        Intent began = StartedWith.now(saved, getIntent());
        // what another app shared into this one (ACTION_SEND or SEND_MULTIPLE: text, files), for the app to take
        made = StartedWith.made(saved, android.os.SystemClock.elapsedRealtimeNanos());
        Shares.take(StartedWith.shared(over(), saved, getIntent(), Shares.waiting.isMadeAgain(made)), made);
        FrameLayout root = rootLayout = new FrameLayout(this);
        // over another app (OverActivity): nothing of the app's own ground, the app draws what is over it alone; else
        // the ground of the theme the person chose (or explicit setDark if already set), the system's where none
        boolean dark = Host.effectiveDark(this, night(getResources().getConfiguration()));
        root.setBackgroundColor(over() ? Color.TRANSPARENT : dark ? Host.groundDark : Host.groundLight);
        MBView view = new MBView(this);
        mbView = view;
        folds = new Folds(this, view);
        // The window can outgrow a portrait compatibility frame after the last configuration or insets callback.
        root.addOnLayoutChangeListener((v, l, t, r, b, oldL, oldT, oldR, oldB) -> {
            if (r - l != oldR - oldL || b - t != oldB - oldT) folds.laidOut();
        });
        FrameLayout.LayoutParams lp = new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT);
        root.addView(view, lp);
        // native views (NativeViews): over the MBView in the tree, so a page there takes its touches, under its
        // surface on the screen; laid out as the MBView is
        NativeViews.layer = new FrameLayout(this);
        layer = NativeViews.layer;
        root.addView(NativeViews.layer, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT));
        // The view inside the system bars; the soft keyboard over its foot is told to it as it moves (Host.imeBottom:
        // the app lays out above it, its composer riding on the keyboard as Compose's imePadding does), the surface
        // itself not resized. Over another app (OverActivity) the view takes the whole window, under the bars too (as
        // the app's ShareActivity is edge to edge: its scrim from the screen's top, its sheet down to its foot), and
        // the bars are said to the app instead (src/hostapi/system.mbt `bars`).
        root.setOnApplyWindowInsetsListener((v, insets) -> {
            Insets bars = insets.getInsets(WindowInsets.Type.systemBars()
                    | WindowInsets.Type.displayCutout());
            windowBars = bars;
            final int barsBottom = bars.bottom;
            if (over()) {
                sayBars(bars);
                bars = Insets.NONE;
            } else if (edge) {
                // edge to edge, as Android's app is and iOS's: its pages run under the status bar, the navigation bar
                // and a cutout at a side (a phone turned sideways), each padded by what they cover (`bars`): what is
                // under them the app's own (a film's black to the screen's edges), not the window's ground beside it
                sayBars(bars);
                bars = Insets.NONE;
            }
            FrameLayout.LayoutParams p = (FrameLayout.LayoutParams) view.getLayoutParams();
            if (p.leftMargin != bars.left || p.topMargin != bars.top
                    || p.rightMargin != bars.right || p.bottomMargin != bars.bottom) {
                p.setMargins(bars.left, bars.top, bars.right, bars.bottom);
                view.setLayoutParams(p);
                FrameLayout.LayoutParams q = (FrameLayout.LayoutParams) layer.getLayoutParams();
                q.setMargins(bars.left, bars.top, bars.right, bars.bottom);
                layer.setLayoutParams(q);
            }
            sayCorners(insets, bars);
            if (!imeMoving) keyboardAt(insets);
            // the window laid out again (opened, folded, split, turned): its size classes and the fold in it said
            folds.laidOut();
            // the keyboard put away by the person (its own key, Back, a swipe), not by the app: what was typed into
            // lets go of the focus, as the Android app's composer does; tapped again, it takes it and the keyboard
            // comes back (the app's own hiding comes after its focus went: Host.imeActive is off by then; a hiding seen
            // after the app asked for it again, the app's still under way: Host.imeAwaited). With a physical keyboard
            // attached (or a compact candidate/shortcut strip under SOFT_KB_MIN_DP, or after a hardware keypress),
            // hiding the IME inset does not blur the focused field.
            int imeInset = insets.getInsets(WindowInsets.Type.ime()).bottom;
            int overPx = ImeRequest.imeOverPx(false, imeInset, barsBottom);
            float overDp = overPx / mbView.density;
            boolean activeView = Host.view == mbView;
            boolean shown = insets.isVisible(WindowInsets.Type.ime());
            if (!shown || !imeShown) hwKeySuppressedSoftKb = false;
            final int epoch = Host.imeSession.mainSession;
            final int vgen = mbView.viewGen;
            boolean hasHwKb = (shown || softKbShown) && Host.keyboard() != 0;
            if (activeView && ImeRequest.shouldBlurOnImeHide(
                    softKbShown, shown, Host.imeSession.mainActive, Host.imeAwaited,
                    mbView.hasWindowFocus(), epoch, hasHwKb)) {
                mbView.toApp(() -> {
                    if (Host.appImeEpoch != epoch || Host.activeViewGen != vgen) return;
                    Native.text(7, "", 0, 0);
                });
            }
            // a keyboard the system brought back with no field of the app's wanting it: put away, unless a native
            // view's field (a page's) has the focus. (The app sent behind with the keyboard up, its field let go of as
            // the keyboard went; brought back, some systems put the keyboard up again over no field, and nothing the
            // app did let go of it: pengxiao 2026-10-25, scrolling a chat did not put it away)
            if (activeView && !imeShown && shown && !Host.imeActive && !Host.imeAwaited && root.findFocus() == mbView) {
                android.view.inputmethod.InputMethodManager imm = Host.imm(mbView);
                if (imm != null) imm.hideSoftInputFromWindow(mbView.getWindowToken(), 0);
            }
            boolean turned = shown != imeShown;
            imeShown = shown;
            softKbShown = ImeRequest.nextSoftKbShown(
                    shown, overDp, activeView && Host.imeSession.mainActive, hasHwKb, hwKeySuppressedSoftKb);
            if (activeView) Host.imeVisible = shown;
            // (the keyboard up: what is typed drawn at the display's highest; gone, let go of as a motion's end is)
            if (turned) mbView.typingChanged();
            if (activeView && shown) Host.onImeShown(mbView);
            return WindowInsets.CONSUMED;
        });
        root.setWindowInsetsAnimationCallback(new WindowInsetsAnimation.Callback(
                WindowInsetsAnimation.Callback.DISPATCH_MODE_CONTINUE_ON_SUBTREE) {
            @Override
            public void onPrepare(WindowInsetsAnimation a) {
                if ((a.getTypeMask() & WindowInsets.Type.ime()) != 0) {
                    imeMoving = true;
                    if (mbView != null) {
                        mbView.setImeMoving(true);
                        mbView.imeMovingStarted();
                    }
                }
            }

            @Override
            public WindowInsets onProgress(WindowInsets insets, java.util.List<WindowInsetsAnimation> running) {
                for (WindowInsetsAnimation a : running) {
                    if ((a.getTypeMask() & WindowInsets.Type.ime()) != 0) {
                        keyboardAt(insets);
                        break;
                    }
                }
                return insets;
            }

            @Override
            public void onEnd(WindowInsetsAnimation a) {
                if ((a.getTypeMask() & WindowInsets.Type.ime()) == 0) return;
                WindowInsets now = root.getRootWindowInsets();
                if (now != null) keyboardAt(now);
                imeMoving = false;
                if (mbView != null) mbView.setImeMoving(false);
                if (Host.view == mbView && now != null && now.isVisible(WindowInsets.Type.ime())) Host.onImeShown(mbView);
            }
        });
        // Android 12+ system splash handoff: keep the system splash visible until MBView has swapped its first app
        // frame (capped at 1500 ms for cold-install shader compilation) and remove the splash overlay immediately on
        // exit (0 ms, no default fade-out over an empty root or mid-flight launch intro).
        // Tell the app when the system splash is held and when it is actually removed so hold timers start after exit.
        if (!over() && !MBView.ONE && Build.VERSION.SDK_INT >= 31) {
            final long splashHoldStartNs = System.nanoTime();
            final boolean[] splashReady = {false};
            final boolean[] splashGone = {false};
            final android.view.ViewTreeObserver.OnPreDrawListener[] preDraw = new android.view.ViewTreeObserver.OnPreDrawListener[1];
            final Runnable[] timeoutRef = new Runnable[1];
            final Runnable[] goneFallbackRef = new Runnable[1];
            final java.util.function.Consumer<String> emitGone = reason -> {
                if (splashGone[0]) return;
                splashGone[0] = true;
                if (splashReady[0]) splashCleanup = null;
                if (goneFallbackRef[0] != null) root.removeCallbacks(goneFallbackRef[0]);
                long totalMs = (System.nanoTime() - splashHoldStartNs) / 1_000_000L;
                Host.log("splash gone: " + reason + " in " + totalMs + " ms");
                Native.post("system", "{\"splash\":false}");
            };
            goneFallbackRef[0] = () -> emitGone.accept("fallback");
            splashCleanup = () -> {
                splashCleanup = null;
                splashReady[0] = true;
                if (timeoutRef[0] != null) root.removeCallbacks(timeoutRef[0]);
                if (goneFallbackRef[0] != null) root.removeCallbacks(goneFallbackRef[0]);
                android.view.ViewTreeObserver vto = root.getViewTreeObserver();
                if (vto.isAlive() && preDraw[0] != null) vto.removeOnPreDrawListener(preDraw[0]);
                emitGone.accept("destroy");
            };
            Native.post("system", "{\"splash\":true}");
            getSplashScreen().setOnExitAnimationListener(splashView -> {
                splashView.remove();
                emitGone.accept("exit_callback");
            });
            final java.util.function.Consumer<String> release = reason -> {
                if (splashReady[0]) return;
                splashReady[0] = true;
                if (timeoutRef[0] != null) root.removeCallbacks(timeoutRef[0]);
                android.view.ViewTreeObserver vto = root.getViewTreeObserver();
                if (vto.isAlive() && preDraw[0] != null) vto.removeOnPreDrawListener(preDraw[0]);
                long heldMs = (System.nanoTime() - splashHoldStartNs) / 1_000_000L;
                Host.log("splash handoff: " + reason + " in " + heldMs + " ms");
                if (splashGone[0]) {
                    splashCleanup = null;
                } else {
                    root.postDelayed(goneFallbackRef[0], 500L);
                }
                root.invalidate();
            };
            timeoutRef[0] = () -> release.accept("timeout");
            preDraw[0] = () -> splashReady[0];
            root.getViewTreeObserver().addOnPreDrawListener(preDraw[0]);
            view.onFirstFrame(() -> release.accept("first_frame"));
            root.postDelayed(timeoutRef[0], 1500L);
        }
        // edge to edge on every version, as Android 15 and later make it (an app targeting them): configure before
        // setContentView so the initial window attachment already spans cutouts and keeps system bars transparent.
        android.view.Window win = getWindow();
        win.setDecorFitsSystemWindows(false);
        if (edge || over()) {
            configureEdgeWindow(win);
        }
        setContentView(root);
        // the bars' icons as dark as the ground under them is light, the chosen theme's (the root's above) until the app says
        // its own (Host.setDark): dark icons on a dark ground till then, they showed a moment late as the app opened
        WindowInsetsController c = getWindow().getInsetsController();
        if (c != null) {
            int bars = WindowInsetsController.APPEARANCE_LIGHT_STATUS_BARS
                    | WindowInsetsController.APPEARANCE_LIGHT_NAVIGATION_BARS;
            c.setSystemBarsAppearance(dark ? 0 : bars, bars);
        }
        applySystemBars();
        Host.applyExcludeFromCapture(this);
        Host.attachView(this, view);
        Host.systemDark = night(getResources().getConfiguration());
        Host.fontScale = getResources().getConfiguration().fontScale;
        if (Host.script != null) Script.start(view);
        // started by an OAuth callback after process death (WebAuth), or a notification's tap / App Link (Notices)
        WebAuth.took(began);
        Notices.from(began);
        // the default network as it changes, told to the app (src/hostapi/system.mbt), while an activity of the app lives
        NetworkWatch.hold(this);
        // screen-reader state cached and synced to C atomic (avoids per-frame JNI/Binder queries)
        A11y.attach(this);
        // the animator duration scale, the colour contrast and the input devices kept as they change (no binder call per frame)
        Host.attachReduceMotion(this);
        Host.attachContrast(this);
        Host.attachInputDevices(this);
        // this build's version code, whether it may install apps, the network's metering and what an earlier run left
        // of an update read ahead on Updates' worker: the app's threads read them from memory (Updates.warmUp)
        Updates.warmUp(this);
    }

    @Override
    protected void onSaveInstanceState(Bundle out) {
        super.onSaveInstanceState(out);
        StartedWith.keeps(out, made, Shares.waiting);
    }

    /**
     * Since when the app has been off screen (elapsedRealtime: deep sleep counted); 0 while on it. The process's, not
     * an activity's: one closed with back and made again later is the same app coming back (as the app's
     * MainActivity's `hidden`). An app's push service reads it too (the app's Push.java: how long the app was away
     * as a push wakes its core).
     */
    static volatile long hiddenAt;

    /**
     * {@link android.os.SystemClock#elapsedRealtime()} timestamp when the app last left the screen,
     * or {@code 0} while on screen (cleared in {@link #onStart()}).
     */
    public static long hiddenAt() {
        return hiddenAt;
    }

    /**
     * How many of the app's activities are started (main thread): it is off the screen once none is. One going over
     * another (OverActivity coming and going) starts before the other stops.
     */
    private static int started;

    /** The Wi-Fi multicast lock held while on screen, when the manifest asks for it (src/hostapi/system.mbt). */
    private android.net.wifi.WifiManager.MulticastLock multicast;

    // ---- the device's heat (Host.thermal), followed while the app is on screen ----
    // The process's, as Host.thermal and the core's flag are: begun as the first of its activities starts (started
    // 0 -> 1) and ended as the last stops (1 -> 0), so one going over another (OverActivity) neither follows it twice
    // nor ends it for the one left. Main thread only.

    /** The application context the following was begun with (null: not followed). */
    private static android.content.Context thermalApp;
    /** The thermal status (moderate or worse: the system slowing the CPU and GPU for the heat). */
    private static android.os.PowerManager.OnThermalStatusChangedListener thermal;
    /** Battery saver (a display held low by it is no step-down for heat). */
    private static android.content.BroadcastReceiver powerSave;
    /** The system's peak refresh rate setting (the user limiting the display to 65 Hz or less: no step-down). */
    private static android.database.ContentObserver peakRate;

    private static final String PEAK_REFRESH_RATE = "peak_refresh_rate";

    /** The setting read and told (unset: 0, the device's default; a read that throws: not followed, no step-down). */
    private static void peakRateRead(android.content.Context app) {
        try {
            float peak = android.provider.Settings.System.getFloat(app.getContentResolver(), PEAK_REFRESH_RATE, 0f);
            Host.thermal.userRateSetting(true, true, peak);
        } catch (RuntimeException e) {
            Host.thermal.userRateSetting(true, false, 0f);
        }
    }

    /**
     * The thermal headroom (Android 11+) asked while followed, every ThermalState.HEADROOM_EVERY_NS (one binder call
     * each, never per frame; asked more often the system answers NaN).
     */
    private static final Runnable headroom = new Runnable() {
        @Override public void run() {
            Host.main.removeCallbacks(this);
            android.content.Context app = thermalApp;
            if (started == 0 || app == null || android.os.Build.VERSION.SDK_INT < 30) return;
            android.os.PowerManager power = app.getSystemService(android.os.PowerManager.class);
            if (power == null) return;
            long now = System.nanoTime();
            if (Host.thermal.headroomDue(now)) {
                float h;
                try {
                    h = power.getThermalHeadroom(10);
                } catch (RuntimeException e) {
                    h = Float.NaN;
                }
                Host.thermal.headroom(h, now);
            }
            Host.main.postDelayed(this, ThermalState.HEADROOM_EVERY_NS / 1_000_000L);
        }
    };

    /** The app come on screen (started 0 -> 1): its heat followed, the display's step-down verified again. */
    private static void thermalStart(android.content.Context context) {
        if (thermalApp != null) return;
        android.content.Context app = context.getApplicationContext();
        thermalApp = app;
        Host.thermal.shown();
        android.database.ContentObserver o = new android.database.ContentObserver(Host.main) {
            @Override public void onChange(boolean self) {
                if (peakRate != this) return;
                peakRateRead(app);
            }
        };
        try {
            app.getContentResolver().registerContentObserver(
                    android.provider.Settings.System.getUriFor(PEAK_REFRESH_RATE), false, o);
            peakRate = o;
        } catch (RuntimeException e) {
            Host.log("peak refresh rate: " + e);
            peakRate = null;
        }
        // (not followed: a limit the user sets could not be told from heat, so no step-down; tried again next start)
        if (peakRate != null) peakRateRead(app);
        else Host.thermal.userRateSetting(false, false, 0f);
        android.os.PowerManager power = app.getSystemService(android.os.PowerManager.class);
        if (power == null) return;
        thermal = Host.thermal::status;
        power.addThermalStatusListener(app.getMainExecutor(), thermal);
        Host.thermal.status(power.getCurrentThermalStatus());
        powerSave = new android.content.BroadcastReceiver() {
            @Override public void onReceive(android.content.Context c, android.content.Intent i) {
                if (powerSave != this) return;
                android.os.PowerManager pm = app.getSystemService(android.os.PowerManager.class);
                if (pm != null) Host.thermal.powerSave(pm.isPowerSaveMode());
            }
        };
        android.content.IntentFilter f =
                new android.content.IntentFilter(android.os.PowerManager.ACTION_POWER_SAVE_MODE_CHANGED);
        if (android.os.Build.VERSION.SDK_INT >= 33) {
            app.registerReceiver(powerSave, f, null, Host.main, android.content.Context.RECEIVER_NOT_EXPORTED);
        } else {
            app.registerReceiver(powerSave, f, null, Host.main);
        }
        Host.thermal.powerSave(power.isPowerSaveMode());
        headroom.run();
    }

    /** The app gone off screen (started 1 -> 0): nothing followed, headroom no longer asked. */
    private static void thermalStop() {
        Host.main.removeCallbacks(headroom);
        android.content.Context app = thermalApp;
        thermalApp = null;
        if (app == null) return;
        if (peakRate != null) {
            try {
                app.getContentResolver().unregisterContentObserver(peakRate);
            } catch (RuntimeException ignored) {
                // (not registered)
            }
            peakRate = null;
        }
        android.os.PowerManager power = app.getSystemService(android.os.PowerManager.class);
        if (power != null && thermal != null) power.removeThermalStatusListener(thermal);
        thermal = null;
        if (powerSave != null) {
            try {
                app.unregisterReceiver(powerSave);
            } catch (IllegalArgumentException ignored) {
                // (not registered)
            }
            powerSave = null;
        }
    }

    @Override
    protected void onStart() {
        super.onStart();
        if (multicast == null && checkSelfPermission(android.Manifest.permission.CHANGE_WIFI_MULTICAST_STATE)
                == android.content.pm.PackageManager.PERMISSION_GRANTED) {
            android.net.wifi.WifiManager wifi = (android.net.wifi.WifiManager) getApplicationContext().getSystemService(WIFI_SERVICE);
            if (wifi != null) {
                multicast = wifi.createMulticastLock("invar-mdns");
                multicast.setReferenceCounted(false);
            }
        }
        if (multicast != null) multicast.acquire();
        boolean cameBack = started++ == 0;
        Streams.behind(false);
        // a newer build ready stays out while the app is in sight (Updates.started)
        Updates.started();
        // the window's size classes and the device's fold, said to the app as they change (src/hostapi/system.mbt)
        folds.start();
        A11y.refresh(this);
        if (cameBack) thermalStart(this);
        // back on screen after a while off it: said to the app (src/hostapi/system.mbt)
        if (hiddenAt != 0) {
            long away = Math.max(0, android.os.SystemClock.elapsedRealtime() - hiddenAt);
            hiddenAt = 0;
            Native.post("system", "{\"shown\":{\"away\":" + away + "}}");
        }
    }

    @Override
    protected void onStop() {
        // the drawing paused once the window is off the screen, not as it starts going: the system's animation of
        // the window going (into the launcher's icon, to the recent apps) moves what it last drew, as a View's
        mbView.onPause();
        if (--started == 0) {
            // a remote screen's sound stops with its picture (Streams.behind); a video playing pauses
            Streams.behind(true);
            NativeViews.behind();
            thermalStop();
        }
        folds.stop();
        if (multicast != null) multicast.release();
        backActive = false;
        backEndedAtNs = 0L;
        if (hiddenAt == 0) hiddenAt = android.os.SystemClock.elapsedRealtime();
        // a newer build ready put in place once the app stays out of sight a while (Updates.stopped)
        Updates.stopped();
        super.onStop();
    }

    /**
     * The system short of memory: what drawing holds beyond its frames given back (MBView.trim). Off the screen it was
     * as the view paused (onStop); on it, a frame with glass makes its textures again as it is drawn.
     */
    @Override
    @SuppressWarnings("deprecation")
    public void onTrimMemory(int level) {
        super.onTrimMemory(level);
        if (mbView == null) return;
        if (level == TRIM_MEMORY_RUNNING_CRITICAL) {
            mbView.trimOnCriticalMemory();
        } else if (level >= TRIM_MEMORY_RUNNING_LOW) {
            mbView.trim();
        }
    }

    @Override
    protected void onDestroy() {
        if (splashCleanup != null) splashCleanup.run();
        NativeViews.cameraActivityDestroyed(this);
        cancelWindowImeRebind();
        NetworkWatch.release();
        super.onDestroy();
    }

    private Runnable splashCleanup;

    private boolean imeMoving;
    /** Whether the soft keyboard was shown, as the insets last said. */
    private boolean imeShown;
    /** Whether a docked on-screen soft keyboard (>= SOFT_KB_MIN_DP) was shown for the active field. */
    private boolean softKbShown;
    /** Suppresses hide-to-blur for the remainder of the current IME show after a physical keypress. */
    private boolean hwKeySuppressedSoftKb;
    private boolean rebindingWindowImeFocus;
    private Runnable windowImeRebindAnim;
    private Runnable windowImeRebindRestore;

    /** Clears soft-keyboard hide-to-blur tracking when a physical key is pressed or a hardware keyboard connects. */
    void onHardwareKeyActive() {
        softKbShown = false;
        hwKeySuppressedSoftKb = true;
    }

    boolean isRebindingWindowImeFocus() {
        return rebindingWindowImeFocus;
    }

    /**
     * Toggles {@code FLAG_ALT_FOCUSABLE_IM} across one traversal frame so {@code ImeFocusController}
     * re-registers this window root with {@code InputMethodManager} when a display move left
     * {@code mCurRootView} detached without cycling window focus.
     */
    void rebindWindowImeFocus(MBView target) {
        if (rebindingWindowImeFocus || target == null || target != mbView || Host.view != mbView) return;
        android.view.Window win = getWindow();
        if (win == null || rootLayout == null) return;
        int flags = win.getAttributes().flags;
        if ((flags & android.view.WindowManager.LayoutParams.FLAG_ALT_FOCUSABLE_IM) != 0) return;
        rebindingWindowImeFocus = true;
        win.addFlags(android.view.WindowManager.LayoutParams.FLAG_ALT_FOCUSABLE_IM);
        windowImeRebindRestore = () -> {
            windowImeRebindRestore = null;
            rebindingWindowImeFocus = false;
            android.view.Window w = getWindow();
            if (w != null) w.clearFlags(android.view.WindowManager.LayoutParams.FLAG_ALT_FOCUSABLE_IM);
        };
        windowImeRebindAnim = () -> {
            windowImeRebindAnim = null;
            if (!rebindingWindowImeFocus || rootLayout == null || windowImeRebindRestore == null) return;
            rootLayout.post(windowImeRebindRestore);
        };
        rootLayout.postOnAnimation(windowImeRebindAnim);
    }

    private void cancelWindowImeRebind() {
        if (rootLayout != null) {
            if (windowImeRebindAnim != null) rootLayout.removeCallbacks(windowImeRebindAnim);
            if (windowImeRebindRestore != null) rootLayout.removeCallbacks(windowImeRebindRestore);
        }
        windowImeRebindAnim = null;
        windowImeRebindRestore = null;
        if (rebindingWindowImeFocus) {
            rebindingWindowImeFocus = false;
            android.view.Window win = getWindow();
            if (win != null) win.clearFlags(android.view.WindowManager.LayoutParams.FLAG_ALT_FOCUSABLE_IM);
        }
    }
    /** The app lays itself out round the system bars (its manifest's dev.invar.edge): its view under them. */
    private static boolean edge;

    /** This activity's own view and native views' layer: the host's (Host.view, NativeViews.layer) while it is resumed. */
    private MBView mbView;
    private FrameLayout rootLayout;
    private FrameLayout layer;
    /** The window's size classes and the device's fold as the system says them (Folds). */
    private Folds folds;
    /** Main-thread policy snapshot for setTurnable on the app thread, independent of rotation overrides. */
    volatile boolean portraitByDefault;

    boolean hasVerticalFold() {
        return folds != null && folds.hasVerticalFold();
    }

    /** Whether this is the app over another app (OverActivity, a subclass: a share sheet over the app it came from). */
    boolean over() {
        return false;
    }

    // Only restore bars this window hid. A share sheet may have been active when the request changed.
    private Integer previousBarsBehavior;

    void applySystemBars() {
        boolean hide = Host.orientation.hidesSystemBars(over());
        if (!hide && previousBarsBehavior == null) return;
        android.view.Window window = getWindow();
        if (window == null || isFinishing() || isDestroyed()) return;
        WindowInsetsController c = window.getInsetsController();
        if (c == null) return;
        if (hide) {
            // Focus and configuration changes can reveal the bars. Keep the original behavior across retries.
            if (previousBarsBehavior == null) previousBarsBehavior = c.getSystemBarsBehavior();
            c.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
            c.hide(WindowInsets.Type.systemBars());
        } else {
            c.setSystemBarsBehavior(previousBarsBehavior);
            c.show(WindowInsets.Type.systemBars());
            previousBarsBehavior = null;
        }
    }

    /** What was last said of being over another app (src/hostapi/system.mbt `over`): null nothing yet. */
    private static Boolean saidOver;

    /** This window's bar insets in pixels, from its last insets dispatch. */
    private Insets windowBars;
    /** The pixels and density last used to tell the app about the bars. */
    private static Insets saidBars;
    private static float saidBarsDensity;

    /** The system bars over the view, said to the app as they change (src/hostapi/system.mbt `bars`): in points. */
    private void sayBars(Insets bars) {
        if (Host.view != mbView) return;
        float d = mbView.density;
        if (d == saidBarsDensity && bars.equals(saidBars)) return;
        saidBars = bars;
        saidBarsDensity = d;
        Native.post("system", String.format(java.util.Locale.ROOT,
                "{\"bars\":{\"top\":%.2f,\"bottom\":%.2f,\"left\":%.2f,\"right\":%.2f}}",
                bars.top / d, bars.bottom / d, bars.left / d, bars.right / d));
    }

    /**
     * This view's screen corners as last measured (sayCorners) and its own keyboard's reach over its foot (keyboardAt),
     * told to the C side (and Host.imeBottom) while it is the host's.
     */
    private final WindowCorners corners = new WindowCorners();

    /** Corner positions in the corner rule's order (WindowCorners): top left, then round it. */
    private static final int[] CORNER_AT = {
        RoundedCorner.POSITION_TOP_LEFT, RoundedCorner.POSITION_TOP_RIGHT,
        RoundedCorner.POSITION_BOTTOM_RIGHT, RoundedCorner.POSITION_BOTTOM_LEFT,
    };

    /**
     * The screen's rounded corners where the view reaches them (@hostapi.display_corner_at), told to the C side as they
     * change while this view is the host's (Native.windowCorners asks for a frame then): from {@code insets} (Android
     * 12, API 31, and later; none before), the view kept in from the window's edges by {@code kept} (the bars, where
     * not edge to edge) and by its own keyboard at its foot. The system says no corner of a window that is not at that
     * corner of the screen (split screen, free-form).
     */
    private void sayCorners(WindowInsets insets, Insets kept) {
        int[] px = {WindowCorners.NONE, WindowCorners.NONE, WindowCorners.NONE, WindowCorners.NONE};
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            for (int k = 0; k < 4; k++) {
                RoundedCorner c = insets.getRoundedCorner(CORNER_AT[k]);
                if (c != null) px[k] = c.getRadius();
            }
        }
        tellCorners(corners.measured(px, kept.left, kept.top, kept.right, kept.bottom, mbView.density,
                Host.view == mbView, WindowCorners.TOLD));
    }

    /**
     * This view the host's again: its own keyboard's reach over its foot the host's (Host.imeBottom: another activity's
     * keyboard is not this one's), and its own corners told, where another activity's view told others meanwhile.
     */
    private void ownCorners() {
        if (Host.view != mbView) return;
        if (Host.imeBottom != corners.ime()) {
            Host.imeBottom = corners.ime();
            mbView.wantFrame();
        }
        tellCorners(corners.owned(WindowCorners.TOLD));
    }

    private static void tellCorners(double[] dp) {
        if (dp != null) Native.windowCorners(dp[0], dp[1], dp[2], dp[3]);
    }

    /**
     * How far the keyboard reaches over the view's foot, told to the view: measured from the window bottom in
     * edge-to-edge / {@code over()} mode (where the view has zero bottom margin), or past the navigation bar otherwise.
     */
    private void keyboardAt(WindowInsets insets) {
        int ime = insets.getInsets(WindowInsets.Type.ime()).bottom;
        int bars = insets.getInsets(WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout()).bottom;
        int over = ImeRequest.imeOverPx(edge || over(), ime, bars);
        // this activity's own; the host's (Host.imeBottom) only while its view is the host's: an activity behind
        // another, its insets late, changes neither what the host's view lays out above nor its corners
        boolean active = Host.view == mbView;
        // (kept as this view's own; the screen's corners stay as they are, the keyboard only covering the view's foot)
        tellCorners(corners.imeAt(over, active, WindowCorners.TOLD));
        if (active && over != Host.imeBottom) {
            Host.imeBottom = over;
            // as it moves (onProgress, within the system's frame for it): drawn in this frame, as the keyboard is
            if (Host.view != null) {
                if (imeMoving) Host.view.frameNow();
                else Host.view.wantFrame();
            }
        }
    }

    boolean isImeMoving() {
        return imeMoving;
    }

    /**
     * Clears stale visible IME state from cached root insets without confirming a pending show
     * request or advancing the {@code imeShown} rising edge (which only fresh inset dispatches own).
     */
    void syncImeInsetsFromRoot() {
        if (rootLayout == null || mbView == null || Host.view != mbView) return;
        WindowInsets now = rootLayout.getRootWindowInsets();
        if (now == null) return;
        if (!imeMoving) keyboardAt(now);
        boolean shown = now.isVisible(WindowInsets.Type.ime());
        if (!shown) {
            boolean turned = imeShown;
            imeShown = false;
            softKbShown = false;
            hwKeySuppressedSoftKb = false;
            Host.imeVisible = false;
            if (turned) mbView.typingChanged();
        } else {
            Host.imeVisible = imeShown;
        }
    }

    /** Brought back (singleTask): by the browser coming back (WebAuth, BrowserLogin), or by a login page's link. */
    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        setIntent(intent);
        WebAuth.took(intent);
        Notices.from(intent);
        Shares.take(intent, android.os.SystemClock.elapsedRealtimeNanos());
        Host.log("activity onNewIntent " + (intent.getData() != null ? intent.getData().getScheme() + "://" + intent.getData().getHost() : "(in front again)"));
        Host.requestFrame();
    }

    // Back: while the app has a page to go back to (Host.backEnabled), the system's back is the app's, its
    // predictive back gesture followed as it goes (Android 14 on: OnBackAnimationCallback; 13: back only once
    // done); otherwise the system's own (leaving the app). Told to the app on its thread by the next frame (MBView.back).
    private boolean backOn;
    private Object backCallback;
    private boolean backActive;
    private int backEdge;
    private int backSteps;
    private float backStartX;
    private float backMaxProgress;
    private float backMaxDx;
    private long backEndedAtNs;

    private void back(int kind, float x, float progress, int edge) {
        MBView v = Host.view;
        if (v == null) return;
        v.back(kind, x / v.density, progress, edge);
    }

    void setBackEnabled(boolean on) {
        if (on == backOn) return;
        backOn = on;
        if (Build.VERSION.SDK_INT < 33) return;  // onBackPressed asks backOn
        OnBackInvokedDispatcher dispatcher = getOnBackInvokedDispatcher();
        if (on) {
            if (Build.VERSION.SDK_INT >= 34) {
                backCallback = new OnBackAnimationCallback() {
                    @Override public void onBackStarted(BackEvent e) {
                        MBView v = Host.view;
                        int vw = v != null ? v.getWidth() : 0;
                        float rawX = e.getTouchX();
                        float tx = BackEventSanitizer.sanitizeCoord(rawX);
                        float prog = BackEventSanitizer.sanitizeProgress(e.getProgress());
                        backEdge = BackEventSanitizer.resolveEdge(e.getSwipeEdge(), rawX, vw);
                        backActive = true;
                        backEndedAtNs = 0L;
                        backSteps = 0;
                        backStartX = tx;
                        backMaxProgress = prog;
                        backMaxDx = 0f;
                        Host.log("back started edge=" + backEdge + " rawEdge=" + e.getSwipeEdge()
                                + " x=" + rawX + " p=" + prog + " w=" + vw);
                        back(0, tx, prog, backEdge);
                    }
                    @Override public void onBackProgressed(BackEvent e) {
                        float rawX = e.getTouchX();
                        float tx = BackEventSanitizer.sanitizeCoord(rawX);
                        float prog = BackEventSanitizer.sanitizeProgress(e.getProgress());
                        if (!backActive) {
                            if (!BackEventSanitizer.shouldSynthesizeStart(false, prog, System.nanoTime(), backEndedAtNs)) {
                                return;
                            }
                            if (prog <= 0f) {
                                onBackStarted(e);
                                return;
                            }
                            MBView v = Host.view;
                            int vw = v != null ? v.getWidth() : 0;
                            backEdge = BackEventSanitizer.resolveEdge(e.getSwipeEdge(), rawX, vw);
                            float edgeOrigin = backEdge == 1 ? vw : 0f;
                            backActive = true;
                            backEndedAtNs = 0L;
                            backSteps = 0;
                            backStartX = edgeOrigin;
                            backMaxProgress = 0f;
                            backMaxDx = 0f;
                            Host.log("back synth-started edge=" + backEdge + " rawEdge=" + e.getSwipeEdge()
                                    + " x=" + rawX + " p=" + prog + " w=" + vw);
                            back(0, edgeOrigin, 0f, backEdge);
                        }
                        backSteps++;
                        if (prog > backMaxProgress) backMaxProgress = prog;
                        float dx = Math.abs(tx - backStartX);
                        if (dx > backMaxDx) backMaxDx = dx;
                        back(1, tx, prog, backEdge);
                    }
                    @Override public void onBackInvoked() {
                        Host.log("back invoked active=" + backActive + " edge=" + backEdge
                                + " steps=" + backSteps + " maxP=" + backMaxProgress + " maxDx=" + backMaxDx);
                        backActive = false;
                        backEndedAtNs = System.nanoTime();
                        back(2, 0, 1, backEdge);
                    }
                    @Override public void onBackCancelled() {
                        Host.log("back cancelled active=" + backActive + " edge=" + backEdge
                                + " steps=" + backSteps + " maxP=" + backMaxProgress + " maxDx=" + backMaxDx);
                        backActive = false;
                        backEndedAtNs = System.nanoTime();
                        back(3, 0, 0, backEdge);
                    }
                };
            } else {
                backCallback = (OnBackInvokedCallback) () -> back(2, 0, 1, 0);
            }
            dispatcher.registerOnBackInvokedCallback(OnBackInvokedDispatcher.PRIORITY_DEFAULT,
                    (OnBackInvokedCallback) backCallback);
        } else if (backCallback != null) {
            dispatcher.unregisterOnBackInvokedCallback((OnBackInvokedCallback) backCallback);
            backCallback = null;
            backActive = false;
            backEndedAtNs = 0L;
        }
    }

    @Override
    @SuppressWarnings("deprecation")
    public void onBackPressed() {
        if (Host.backWanted) back(2, 0, 1, 0);
        else super.onBackPressed();
    }

    /** This activity's host again before `onResume` runs (a system answer arrives ahead of `onResume`). */
    private void takeHost() {
        Host.attachView(this, mbView);
        syncDensity();
        ownCorners();
    }

    /** A picker's answer (Picks: the photo picker, the documents UI, the camera). */
    @Override
    @SuppressWarnings("deprecation")
    protected void onActivityResult(int request, int result, Intent data) {
        takeHost();
        if (!Picks.answered(request, result, data)
                && !Keeps.answered(request, result, data)
                && !NativeViews.fileChooserAnswered(request, result, data)
                && !Updates.installConfirmAnswered(request)) {
            super.onActivityResult(request, result, data);
        }
    }

    /** The system's answer to POST_NOTIFICATIONS (Notices: asked as notifications are turned on, or once at first). */
    @Override
    public void onRequestPermissionsResult(int request, String[] permissions, int[] results) {
        takeHost();
        if (request == Gallery.ASK) {
            Gallery.answered();
            return;
        }
        if (request == Notices.ASK) {
            Notices.answered(results.length == 0, results.length > 0 && results[0] == android.content.pm.PackageManager.PERMISSION_GRANTED);
            return;
        }
        if (request == Mic.ASK) {
            Mic.answered(results.length > 0 && results[0] == android.content.pm.PackageManager.PERMISSION_GRANTED);
            return;
        }
        if (NativeViews.cameraPermissionAnswered(this, request, results)) return;
        super.onRequestPermissionsResult(request, permissions, results);
    }

    /**
     * Spans the window across all display cutouts (including long-edge cutouts on foldables/landscape) and keeps
     * system bars transparent without system-enforced contrast scrims.
     */
    @SuppressWarnings("deprecation")
    private static void configureEdgeWindow(android.view.Window win) {
        android.view.WindowManager.LayoutParams a = win.getAttributes();
        a.layoutInDisplayCutoutMode = android.view.WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS;
        win.setAttributes(a);
        win.addFlags(android.view.WindowManager.LayoutParams.FLAG_DRAWS_SYSTEM_BAR_BACKGROUNDS);
        win.setStatusBarColor(Color.TRANSPARENT);
        win.setNavigationBarColor(Color.TRANSPARENT);
        win.setStatusBarContrastEnforced(false);
        win.setNavigationBarContrastEnforced(false);
    }

    /** Whether a configuration is in night mode (the system's dark theme). */
    private static boolean night(android.content.res.Configuration c) {
        return (c.uiMode & android.content.res.Configuration.UI_MODE_NIGHT_MASK) == android.content.res.Configuration.UI_MODE_NIGHT_YES;
    }

    /** Refresh the pixel-to-point conversion while Android keeps the activity and its surface. */
    private void syncDensity() {
        float next = getResources().getDisplayMetrics().density;
        if (!mbView.updateDensity(next)) return;
        Host.log("density " + next);
        boolean active = Host.view == mbView;
        if (active) saidBars = null;
        if ((edge || over()) && windowBars != null) sayBars(windowBars);
        tellCorners(corners.rescale(next, active, WindowCorners.TOLD));
        rootLayout.requestApplyInsets();
    }

    /** Configuration changed without recreating the activity. */
    @Override
    public void onConfigurationChanged(android.content.res.Configuration c) {
        super.onConfigurationChanged(c);
        syncDensity();
        // a fold opened or closed: a phone's screen upright only, a tablet's as turned (Folds.wantsPortraitLock)
        Host.holdUpright(this);
        applySystemBars();
        // the system's size of words changed (configChanges has fontScale): the next frame draws words at it
        if (c.fontScale != Host.fontScale) {
            Host.fontScale = c.fontScale;
            Host.requestFrame();
        }
        boolean dark = night(c);
        // Always sync this activity's own bars and safe-area ground when following theme pref / system dark
        // (another live activity such as OverActivity may have already updated process-wide Host.systemDark).
        int darkActions = ThemePrefs.configChangeActions(Host.explicitDark, Host.systemDark, dark);
        if ((darkActions & 1) != 0) {
            Host.applyDark(this, Host.effectiveDark(this, dark));
        }
        if ((darkActions & 2) != 0) {
            Host.systemDark = dark;
            Host.requestFrame();
        }
        // (configChanges has screenSize, smallestScreenSize and screenLayout: an opened or folded phone's window too)
        folds.laidOut();
    }

    @Override
    protected void onPause() {
        super.onPause();
        cancelWindowImeRebind();
        // the core hears the app left the front (its drawing goes on until the window is off the screen: onStop)
        Host.resumed = false;
        NativeViews.pauseCameras();
        BrowserLogin.onActivityPause();
        Host.tellAppState();
        WebAuth.paused();
        Tilt.onPause();
    }

    @Override
    protected void onResume() {
        super.onResume();
        Tilt.onResume();
        // the host's this activity's again (the app over another app, OverActivity, came and went meanwhile)
        Host.attachView(this, mbView);
        applySystemBars();
        syncDensity();
        Host.holdUpright(this);
        // (changed while paused: read again; not followed yet: registered again)
        Host.attachReduceMotion(this);
        Host.attachContrast(this);
        Host.attachInputDevices(this);
        if ((edge || over()) && windowBars != null) sayBars(windowBars);
        ownCorners();
        syncImeInsetsFromRoot();
        folds.laidOut();
        // Re-apply effective dark state in case OverActivity called setDark or system dark changed while paused.
        Host.applyDark(this, Host.effectiveDark(this, night(getResources().getConfiguration())));
        Host.applyExcludeFromCapture(this);
        NativeViews.moveTo(layer);
        // (the streams' layers under this activity's surface, where it has one)
        StreamLayer.parentFrom(mbView);
        Native.overOther(over());
        mbView.onResume();
        // back as the app has it now, whatever this activity was told before (Host.backWanted)
        setBackEnabled(Host.backWanted);
        Host.resumed = true;
        NativeViews.resumeCameras();
        BrowserLogin.onActivityResume();
        Notices.resumed(this);
        Host.tellAppState();
        // (after onNewIntent: the browser come back is told before this)
        WebAuth.resumed();
        // back from giving the leave to install apps: a newer build ready goes on (Updates.resumed)
        Updates.resumed();
        // whether it is over another app, said to the app as it changes (src/hostapi/system.mbt `over`)
        if (saidOver == null || saidOver != over()) {
            saidOver = over();
            Native.post("system", "{\"over\":" + over() + "}");
        }
    }

    @Override
    public void onWindowFocusChanged(boolean has) {
        super.onWindowFocusChanged(has);
        if (Host.view != mbView) return;
        Host.focused = has;
        if (has) {
            applySystemBars();
            NativeViews.focused();
            syncImeInsetsFromRoot();
            if (rootLayout != null) rootLayout.requestApplyInsets();
        }
        Host.windowFocused(has);
        Host.tellAppState();
    }

    /**
     * Whether the test hooks of the intent are taken: any build on the emulator (its hardware ranchu, goldfish before
     * it), unless it is told to be taken as a phone (`adb shell setprop debug.invar.as_phone 1`, to try a phone's way
     * there); on a phone a debug build the shell has opened them in (`adb shell setprop debug.invar.hooks 1`). A debug
     * property is set by the shell alone, no app: another app on the phone opens no hook.
     */
    private boolean testHooks() {
        boolean emulator = Build.HARDWARE.equals("ranchu") || Build.HARDWARE.equals("goldfish");
        boolean debug = (getApplicationInfo().flags & android.content.pm.ApplicationInfo.FLAG_DEBUGGABLE) != 0;
        boolean open = DebugProps.hooksOpen(emulator, debug, () -> debugProperty("debug.invar.as_phone"),
                () -> debugProperty("debug.invar.hooks"));
        if (!open && getIntent().getExtras() != null) {
            Bundle x = getIntent().getExtras();
            if (x.containsKey("env") || x.containsKey("script") || x.containsKey("bench") || x.containsKey("shot_at"))
                Host.log("test hooks not taken: a phone's (debug.invar.hooks 1 opens them in a debug build)");
        }
        return open;
    }

    /** A debug property switch as getprop prints it ("" where it is not set); null where it is not known. */
    private static String debugProperty(String name) {
        try {
            Process p = new ProcessBuilder("getprop", name).start();
            String v = new java.io.BufferedReader(new java.io.InputStreamReader(p.getInputStream())).readLine();
            if (p.waitFor() != 0) return null;
            return v == null ? "" : v.trim();
        } catch (Exception e) {
            return null;
        }
    }
}
