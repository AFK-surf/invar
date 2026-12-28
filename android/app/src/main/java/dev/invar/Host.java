package dev.invar;

import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.view.InputDevice;
import android.view.inputmethod.InputMethodManager;

/**
 * What the C host calls back into Java for (from the app's thread: MBView's), plus public static
 * read-only host state and logging helpers for downstream Android apps in their own Java package.
 */
public final class Host {
    private Host() {}

    static volatile MainActivity activity;
    static MBView view;

    /**
     * The most recently attached {@link MainActivity}, or {@code null} before creation.
     * Callers on background threads should check {@link MainActivity#isDestroyed()} before UI use.
     */
    public static MainActivity activity() {
        return activity;
    }

    /** Whether the host activity is currently resumed on screen. */
    public static boolean isResumed() {
        return resumed;
    }

    /** Shared main-looper {@link Handler} for posting UI-thread work from background threads. */
    public static Handler mainHandler() {
        return main;
    }
    /** Monotonic generation of the active MBView (main thread write, app thread read for gating). */
    static volatile int activeViewGen = 1;
    private static final Object appViewGenLock = new Object();
    /** View generation last acknowledged on the app thread (synchronized monotonic update). */
    private static volatile int appHandledViewGen = 1;

    static void attachView(MainActivity a, MBView v) {
        activity = a;
        if (v == null) return;
        MBView prev = view;
        if (prev == v) {
            if (v.viewGen != activeViewGen) v.viewGen = activeViewGen;
            return;
        }
        if (prev == null) {
            v.viewGen = activeViewGen;
            view = v;
            return;
        }
        prev.invalidateInputConnections();
        boolean carryShow = imeVisible || imeRequest.hasPendingShowFor(prev.viewGen, imeSession.mainSession);
        cancelImeRetry();
        imeRequest.drop();
        final int next = activeViewGen + 1 <= 0 ? 1 : activeViewGen + 1;
        activeViewGen = next;
        v.viewGen = next;
        view = v;
        imeSession.onViewSwitched(next, imeSent, carryShow);
        v.toApp(() -> {
            synchronized (appViewGenLock) {
                if (next < appHandledViewGen) return;
                appHandledViewGen = next;
            }
            Native.text(12, "", next, 0);
        });
    }
    /** This build's versionName (@hostapi.app_version_string), kept from MainActivity.onCreate's PackageInfo. */
    static volatile String versionName;
    /** The app's files folder's path (@hostapi.data_root), found once. */
    private static volatile String filesDir;
    /** Whether a system WebView package is there (@hostapi.web_view_available): 0 not looked for, 1 here, -1 not. */
    private static volatile int webViewHere;

    /** The app's files folder ({@link Context#getFilesDir}), found once; "" before the activity is there. */
    static String dataRoot() {
        String d = filesDir;
        if (d != null) return d;
        Context c = activity;
        if (c == null) return "";
        try {
            java.io.File f = c.getApplicationContext().getFilesDir();
            d = f != null ? f.getAbsolutePath() : "";
        } catch (RuntimeException e) {
            d = "";
        }
        if (!d.isEmpty()) filesDir = d;
        return d;
    }

    static int localeCompare(byte[] a, byte[] b, byte[] tag) {
        java.nio.charset.Charset utf8 = java.nio.charset.StandardCharsets.UTF_8;
        String locale = new String(tag, utf8);
        java.text.Collator collator = java.text.Collator.getInstance(
                locale.isEmpty() ? java.util.Locale.getDefault() : java.util.Locale.forLanguageTag(locale));
        return Integer.signum(collator.compare(new String(a, utf8), new String(b, utf8)));
    }

    /** The person's languages, most preferred first, as BCP-47 tags with commas between ({@link android.os.LocaleList}). */
    static String preferredLanguages() {
        return android.os.LocaleList.getDefault().toLanguageTags();
    }

    /** Whether a system WebView package is there to show pages ({@link android.webkit.WebView#getCurrentWebViewPackage}). */
    static boolean webViewAvailable() {
        int h = webViewHere;
        if (h == 0) {
            boolean here;
            try {
                here = android.webkit.WebView.getCurrentWebViewPackage() != null;
            } catch (RuntimeException e) {
                here = false;
            }
            h = here ? 1 : -1;
            webViewHere = h;
        }
        return h > 0;
    }

    /** This build's versionName, "" where the package says none. */
    static String versionName() {
        String v = versionName;
        return v != null ? v : "";
    }

    static String script;
    /** Whether this run took its intent's test hooks (MainActivity.testHooks): an emulator's, or a debug build's. */
    static volatile boolean hooks;
    static int bench;
    /** A picture at a declared moment (--ei shot_at MS; -1: none): MBView's frames on a clock of their own. */
    static int shotAt = -1;
    static final Handler main = new Handler(Looper.getMainLooper());

    /**
     * Whether the device is slowed for its heat (MainActivity's thermal status, headroom and battery saver; MBView's
     * frames for a display stepped down): told to the core on the main thread as it changes, glass drawn solid till it
     * cools (@hostapi.thermal_throttled), a frame asked only when throttling starts or ends.
     */
    static final ThermalState thermal = new ThermalState((cause, hotChanged) -> main.post(() -> {
        Native.thermal(cause);
        if (hotChanged) requestFrame();
    }), Native::thermalDiag);

    // the focused field's active flag (read by MBView.typing and MainActivity) and main-thread IME state machine
    static volatile boolean imeActive;
    static final ImeSession imeSession = new ImeSession();
    /** The soft keyboard's height over the app's view, in px, as it moves (MainActivity): MBView lays out above it. */
    static volatile int imeBottom;

    /**
     * INVAR_IME_LOG=1: what the input method asks of the field, and what it is told (the person's words), on the log;
     * taken only with the test hooks (as {@link #driven}), so no build's own environment turns it on for a person.
     */
    static boolean imeLog() { return hooks && "1".equals(Env.get("INVAR_IME_LOG")); }

    /**
     * Whether someone drives this run: the test hooks taken ({@link MainActivity}'s testHooks) and a script,
     * INVAR_SCRIPT, INVAR_DRIVE or INVAR_DRIVE_B64 given. Only such a run's log has what the person gave (a
     * notification's words, a link they opened), which its script checks; any other's has how long it is (UTF-16 code
     * units) or of a link its scheme and host, as the log is logcat's and the app's file, and a bug report takes it.
     */
    static boolean driven() {
        return hooks && (script != null || Env.get("INVAR_SCRIPT") != null
                || Env.get("INVAR_DRIVE") != null
                || Env.get("INVAR_DRIVE_B64") != null);
    }

    /** The activity resumed, and its window with the focus (MainActivity): what Native.appState is told. */
    static volatile boolean resumed, focused;

    /** 1 while the app is shown (resumed), | 2 while its window also has the focus (in front). */
    static int appState() {
        return (resumed ? 1 : 0) | (resumed && focused ? 2 : 0);
    }

    /** What the app was last told of it (-1: nothing yet): told only as it changes, the same said again telling nothing. */
    private static int toldAppState = -1;

    /** Tells the app (on its thread), only as it changes. */
    static synchronized void tellAppState() {
        int s = appState();
        if (s == toldAppState || view == null) return;
        toldAppState = s;
        view.toApp(() -> Native.appState(s));
    }

    /** The system in night mode (MainActivity: its configuration's uiMode, kept as it changes): @hostapi.system_dark. */
    static volatile boolean systemDark;
    /** The system's size of words (MainActivity: its configuration's fontScale, kept as it changes): @hostapi.font_scale. */
    static volatile float fontScale = 1f;

    static float fontScale() {
        return fontScale;
    }

    /** What a frame reads of the system's animator duration scale and input devices, kept as they change. */
    static final HostInputCache inputCache = new HostInputCache();

    /** What the app is used with (@hostapi.native_pointing): keyboard and mouse (2) where a mouse or a touchpad is
     * among the input devices (DeX, ChromeOS, a mouse plugged in), else touch (1). Read from memory (inputCache), kept
     * as devices come, go or change: no device scan per frame. */
    static int nativePointing() {
        return inputCache.nativePointing();
    }

    /** Whether a keyboard is at hand now (@hostapi.keyboard): a physical keyboard of letters among the input devices (1;
     * not the on-screen one), else 0. Read from memory (inputCache); a frame asked for as a device comes or goes, so
     * they are said, or not, at once. */
    static int keyboard() {
        return inputCache.keyboard();
    }

    /**
     * The input devices looked at in one pass (a mouse or touchpad; a keyboard of letters), on the main thread only,
     * kept in inputCache; a frame asked for where what a frame reads changed. A scan that throws keeps what was kept.
     */
    static void refreshInputDevices() {
        boolean pointer = false, letters = false;
        try {
            for (int id : InputDevice.getDeviceIds()) {
                InputDevice d = InputDevice.getDevice(id);
                if (d == null || d.isVirtual()) continue;
                if (d.supportsSource(InputDevice.SOURCE_MOUSE) || d.supportsSource(InputDevice.SOURCE_TOUCHPAD)) pointer = true;
                if (d.supportsSource(InputDevice.SOURCE_KEYBOARD) && d.getKeyboardType() == InputDevice.KEYBOARD_TYPE_ALPHABETIC) letters = true;
                if (pointer && letters) break;
            }
        } catch (RuntimeException e) {
            log("input devices: " + e);
            return;
        }
        if (inputCache.updateInputDevices(pointer, letters)) requestFrame();
    }

    /** InputManager's device listener, once registered (main thread; null: not followed, tried again next attach). */
    private static android.hardware.input.InputManager.InputDeviceListener inputListener;

    /**
     * InputManager's device listener registered once for the app (main thread only: MainActivity.onCreate / onResume;
     * a registration that failed is tried again at the next): each device that comes, goes or changes looks at the
     * devices again (a keyboard come: a physical key active). The devices looked at now.
     */
    static void attachInputDevices(Context ctx) {
        if (ctx == null) return;
        Context app = ctx.getApplicationContext();
        if (app == null) app = ctx;
        if (inputListener == null) {
            android.hardware.input.InputManager.InputDeviceListener l = new android.hardware.input.InputManager.InputDeviceListener() {
                @Override public void onInputDeviceAdded(int id) {
                    refreshInputDevices();
                    if (inputCache.keyboard() != 0) hardwareKeyActive();
                }
                @Override public void onInputDeviceRemoved(int id) { refreshInputDevices(); }
                @Override public void onInputDeviceChanged(int id) { refreshInputDevices(); }
            };
            try {
                android.hardware.input.InputManager im = app.getSystemService(android.hardware.input.InputManager.class);
                if (im == null) {
                    log("input device listener: no InputManager");
                } else {
                    im.registerInputDeviceListener(l, main);
                    inputListener = l;
                }
            } catch (RuntimeException e) {
                log("input device listener: " + e);
            }
        }
        refreshInputDevices();
    }

    /**
     * Clears the active activity's docked soft-keyboard tracking when a physical key is pressed or a hardware
     * keyboard connects, so an auto-hidden soft keyboard does not blur the focused field.
     */
    static void hardwareKeyActive() {
        MainActivity a = activity;
        if (a != null) a.onHardwareKeyActive();
    }

    /** Whether a service reads the screen (@hostapi.a11y_on; A11y.on). */
    static boolean a11yOn() {
        return A11y.on();
    }

    /** What the app's widgets are now (@hostapi.a11y_tree, from the app's thread): the view's virtual nodes made of it. */
    static void a11yTree(String lines) {
        main.post(() -> {
            MBView v = view;
            if (v != null) v.a11y().set(lines);
        });
    }

    static boolean systemDark() {
        return systemDark;
    }

    /**
     * The theme the person chose in the app ("light", "dark" or "system"), kept by the host for the next start, before
     * the app has drawn anything: the window's ground and the bars' icons as the app will draw them (initialDark), not
     * the system's for a moment. Only the choice is kept, never what the app last drew (setDark: a film's or a reader's
     * page dark for a while). The app tells it as it changes (saveThemePref); "system" until it has.
     */
    private static final String THEME_PREFS = ThemePrefs.PREFS, THEME_KEY = ThemePrefs.KEY;
    private static boolean nightModeSynced;

    /**
     * The choice kept: where this host keeps it, else where a build before it kept it (ThemePrefs.LEGACY_PREFS), so an
     * update over one keeps the person's light or dark from its first frame on.
     */
    public static String cachedThemePref(Context c) {
        try {
            android.content.SharedPreferences prefs = c.getSharedPreferences(THEME_PREFS, Context.MODE_PRIVATE);
            String now = prefs.contains(THEME_KEY) ? prefs.getString(THEME_KEY, "system") : null;
            String before = now != null ? null
                    : c.getSharedPreferences(ThemePrefs.LEGACY_PREFS, Context.MODE_PRIVATE).getString(THEME_KEY, null);
            return ThemePrefs.pick(now, before);
        } catch (RuntimeException e) {
            return "system";
        }
    }

    /** Whether the app starts dark: as the person chose, else as the system is (`systemNight`: the configuration's). */
    public static boolean initialDark(Context c, boolean systemNight) {
        switch (cachedThemePref(c)) {
            case "dark": return true;
            case "light": return false;
            default: return systemNight;
        }
    }

    /**
     * The person's choice kept (anything but "light", "dark" or "system" ignored), and on Android 12 and later given to the
     * system as the app's own night mode (UiModeManager.setApplicationNightMode, which the system keeps): its splash
     * screen on the next start drawn in it too. With "light" or "dark" the app's configuration (its uiMode, and so
     * systemDark) says the chosen one, not the system's: the app reads systemDark only for "system", which gives the
     * system's back (MODE_NIGHT_AUTO), told as a configuration change (MainActivity.onConfigurationChanged).
     */
    public static void saveThemePref(Context c, String pref) {
        if (!"light".equals(pref) && !"dark".equals(pref) && !"system".equals(pref)) return;
        android.content.SharedPreferences prefs = c.getSharedPreferences(THEME_PREFS, Context.MODE_PRIVATE);
        boolean changed = !prefs.contains(THEME_KEY) || !pref.equals(prefs.getString(THEME_KEY, "system"));
        if (changed) prefs.edit().putString(THEME_KEY, pref).apply();
        if (android.os.Build.VERSION.SDK_INT >= 31 && (changed || !nightModeSynced)) {
            nightModeSynced = true;
            android.app.UiModeManager ui = c.getSystemService(android.app.UiModeManager.class);
            if (ui != null) ui.setApplicationNightMode("dark".equals(pref) ? android.app.UiModeManager.MODE_NIGHT_YES
                    : "light".equals(pref) ? android.app.UiModeManager.MODE_NIGHT_NO : android.app.UiModeManager.MODE_NIGHT_AUTO);
        }
    }

    /** What shows under the system bars (the app's view is inside them), light and dark: MainActivity's dev.invar.ground. */
    static int groundLight = android.graphics.Color.rgb(245, 245, 247), groundDark = 0xFF1B1C1F;

    /** Explicit app override from {@link #setDark}: -1 follows theme pref / system night mode, 0 light, 1 dark. */
    static volatile int explicitDark = -1;

    /** Effective dark state for system bars and safe-area ground on startup or live system theme changes. */
    static boolean effectiveDark(Context c, boolean systemNight) {
        return ThemePrefs.effectiveDark(explicitDark, cachedThemePref(c), systemNight);
    }

    /** Applies dark or light system-bar icon contrast and root safe-area ground on the UI thread. */
    static void applyDark(MainActivity a, boolean dark) {
        android.view.WindowInsetsController c = a.getWindow().getInsetsController();
        if (c != null) {
            int light = android.view.WindowInsetsController.APPEARANCE_LIGHT_STATUS_BARS
                    | android.view.WindowInsetsController.APPEARANCE_LIGHT_NAVIGATION_BARS;
            c.setSystemBarsAppearance(dark ? 0 : light, light);
        }
        // what shows under the bars (the app's view is inside them): the dark page's ground, else as it was; none
        // over another app
        android.view.ViewGroup content = a.findViewById(android.R.id.content);
        if (content != null && content.getChildCount() > 0 && !a.over()) {
            content.getChildAt(0).setBackgroundColor(dark ? groundDark : groundLight);
        }
    }

    /** The app drawn dark or light (@hostapi.set_dark): the system bars' icons light over it or dark, as the Android app's. */
    static void setDark(boolean dark) {
        explicitDark = dark ? 1 : 0;
        main.post(() -> {
            if (activity == null) return;
            applyDark(activity, dark);
        });
    }

    /** Orientation overrides kept across pre-Activity calls and fold/config changes (main thread writes). */
    static final OrientationState orientation = new OrientationState();

    /** Primary-window capture exclusion state ({@code FLAG_SECURE}), preserved across Activity recreation. */
    static final WindowCaptureState captureState = new WindowCaptureState();

    private static final WindowCaptureState.UiDispatcher CAPTURE_UI = new WindowCaptureState.UiDispatcher() {
        @Override
        public boolean isUiThread() {
            return Looper.myLooper() == Looper.getMainLooper();
        }

        @Override
        public boolean post(Runnable action) {
            return main.post(action);
        }
    };

    private static WindowCaptureState.WindowTarget captureTarget(MainActivity a) {
        if (a == null) return null;
        return new WindowCaptureState.WindowTarget() {
            @Override
            public boolean isAlive() {
                return !a.isFinishing() && !a.isDestroyed() && a.getWindow() != null;
            }

            @Override
            public boolean setSecure(boolean exclude) {
                android.view.Window win = a.getWindow();
                if (win == null || a.isFinishing() || a.isDestroyed()) return false;
                if (exclude) {
                    win.addFlags(android.view.WindowManager.LayoutParams.FLAG_SECURE);
                } else {
                    win.clearFlags(android.view.WindowManager.LayoutParams.FLAG_SECURE);
                }
                return true;
            }

            @Override
            public Object identity() {
                return a;
            }
        };
    }

    /**
     * Toggles {@link android.view.WindowManager.LayoutParams#FLAG_SECURE} on the primary Activity window
     * ({@code wid == 0}). Returns {@code false} for non-zero {@code wid} or when no live Activity window exists.
     */
    static boolean windowSetExcludeFromCapture(int wid, boolean exclude) {
        return captureState.setExcludeFromCapture(
                wid, exclude, captureTarget(activity), CAPTURE_UI, () -> captureTarget(activity));
    }

    /** Synchronizes the current {@code FLAG_SECURE} state onto {@code a} on the UI thread (no-op if never set). */
    static void applyExcludeFromCapture(MainActivity a) {
        captureState.syncToTarget(captureTarget(a));
    }

    /** Apply transient immersive system-bar visibility for {@link #setSideways}. */
    static void applySidewaysBars(android.app.Activity a, boolean on) {
        android.view.WindowInsetsController c = a.getWindow().getInsetsController();
        if (c != null) {
            c.setSystemBarsBehavior(android.view.WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
            if (on) c.hide(android.view.WindowInsets.Type.systemBars());
            else c.show(android.view.WindowInsets.Type.systemBars());
        }
    }

    /**
     * Turned sideways for a film (@hostapi.set_sideways): landscape asked for (a phone with rotation
     * locked turns too) and the system bars away, a swipe bringing them for a while; off, upright and the bars back.
     */
    static void setSideways(boolean on) {
        main.post(() -> {
            orientation.setSideways(on);
            if (activity == null) return;
            boolean over = activity instanceof MainActivity && ((MainActivity) activity).over();
            if (!over) applySidewaysBars(activity, on);
            holdUpright(activity);
            log(on ? "sideways: landscape, the system bars away" : "sideways: upright");
        });
    }

    /**
     * A phone held upright only let turn as the person holds it (@hostapi.set_turnable, a station's screen looked at):
     * the user's rotation, so with the rotation lock on the system offers its turn button as the phone is turned (it
     * offers none to a fixed portrait); off, upright only again. Whether the device is one held upright (a phone).
     */
    static boolean setTurnable(boolean on) {
        android.app.Activity a = activity;
        boolean phone = a != null && upright(a.getResources().getConfiguration())
                == android.content.pm.ActivityInfo.SCREEN_ORIENTATION_PORTRAIT;
        main.post(() -> {
            orientation.setTurnable(on);
            if (activity != null) holdUpright(activity);
        });
        return phone;
    }

    /**
     * Which way the activity asks to be held while the app has not turned it (setSideways off): a phone upright only
     * (a touch device whose short side is under 600 dp: a phone, a fold's outer screen), a tablet or an opened fold's
     * inner screen as the person turns it. Android 16 lets a large screen ignore it, as is meant.
     */
    static int upright(android.content.res.Configuration c) {
        return c.smallestScreenWidthDp < 600 ? android.content.pm.ActivityInfo.SCREEN_ORIENTATION_PORTRAIT
                : android.content.pm.ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED;
    }

    /**
     * The activity's held way set again as its screen may have changed (made, a fold opened or closed), or as the app
     * sets sideways / lets it turn (setSideways / setTurnable).
     */
    static void holdUpright(android.app.Activity a) {
        boolean over = a instanceof MainActivity && ((MainActivity) a).over();
        int mode = orientation.modeFor(over);
        if (mode == OrientationState.MODE_KEEP) return;
        if (mode == OrientationState.MODE_SIDEWAYS) {
            a.setRequestedOrientation(android.content.pm.ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE);
            return;
        }
        a.setRequestedOrientation(mode == OrientationState.MODE_USER
                ? android.content.pm.ActivityInfo.SCREEN_ORIENTATION_USER
                : upright(a.getResources().getConfiguration()));
    }

    /**
     * The soft keyboard asked for and not taken yet (main thread). Asked of the input method itself (showSoftInput), in
     * every window: WindowInsetsController.show needs the window to control the keyboard's insets, which the system
     * keeps to itself in a split, floating or vendor's side-by-side window, some of which are not said to be
     * multi-window, and asks nothing where it takes the keyboard for shown already.
     */
    private static final ImeRequest imeRequest = new ImeRequest();
    private static final long IME_RETRY_DELAY_MS = 250L;
    private static int imeRetryGen;
    private static Runnable imeRetryTask;
    /** The soft keyboard shown, as the insets last said (MainActivity; read on the app's thread too: MBView.typing). */
    static volatile boolean imeVisible;
    /** The app asked for the keyboard and it has not shown since: a hiding seen meanwhile is the one before the
     *  asking (the app's own, still under way), not the person putting it away (MainActivity's text 7). Set as
     *  imeActive is, on the app's thread, so the two never disagree. */
    static volatile boolean imeAwaited;
    /** Fingers lifted off the view (MBView, main thread), and as many as setIme had seen. */
    static volatile int lifts;
    private static volatile int liftsSeen;

    static void onImeShown(MBView from) {
        if (from == null || view != from) return;
        imeRequest.confirmShown(from.viewGen);
        imeAwaited = false;
        cancelImeRetry();
    }

    private static void cancelImeRetry() {
        imeRetryGen++;
        if (imeRetryTask != null) {
            main.removeCallbacks(imeRetryTask);
            imeRetryTask = null;
        }
    }

    private static void scheduleImeRetry(MBView target) {
        cancelImeRetry();
        final int gen = imeRetryGen;
        Runnable task = () -> {
            if (gen != imeRetryGen) return;
            imeRetryTask = null;
            MBView v = view;
            MainActivity aAct = activity;
            if (v == null || v != target || aAct == null) return;
            aAct.syncImeInsetsFromRoot();
            if (!canTakeFocus(v, false)) {
                imeRequest.drop();
                imeAwaited = false;
                return;
            }
            if (!imeRequest.canRetry(
                    v.viewGen, imeSession.mainSession, imeVisible, aAct.isImeMoving(),
                    imeSession.mainActive, v.hasWindowFocus(), keyboard() != 0)) {
                return;
            }
            InputMethodManager imm = imm(v);
            if (imm == null) return;
            if (imeLog()) log("ime: post-show retry after display/service handoff");
            imeRequest.consumeRetry();
            startInput(v, imm, false, true);
            imeRequest.ask(port(v, imm));
        };
        imeRetryTask = task;
        main.postDelayed(task, IME_RETRY_DELAY_MS);
    }

    /** The window has the focus or lost it (MainActivity.onWindowFocusChanged): the input method started again where it
     * was lost meanwhile, what is owed asked for, and said ("IME owed: show" asked now, "waiting" on the view being
     * served, "none"). Posted: the system gives the window's view to the input method only after telling this. */
    static void windowFocused(boolean has) {
        if (!has) return;
        if (secretClearPending) retryDueSecretClear();
        main.post(() -> {
            MBView v = view;
            MainActivity aAct = activity;
            if (v == null || !v.hasWindowFocus()) return;
            InputMethodManager imm = imm(v);
            if (imm == null) return;
            if (imeRequest.dropIfTargetChanged(v.viewGen, imeSession.mainSession)) {
                cancelImeRetry();
                imeAwaited = false;
            }
            if (imeSession.needsReconnect(imeConnected(v, imm), false)) startInput(v, imm, false, false);
            boolean owed = imeRequest.owedFor(v.viewGen, imeSession.mainSession);
            if (owed) {
                if (!canTakeFocus(v, false)) {
                    imeRequest.drop();
                    cancelImeRetry();
                    imeAwaited = false;
                } else {
                    showOwedIme();
                    if (!imeVisible && imeSession.mainActive) scheduleImeRetry(v);
                }
            } else if (aAct != null && imeRequest.shouldResumeOnWindowFocus(
                    v.viewGen, imeSession.mainSession, imeVisible, aAct.isImeMoving(),
                    imeSession.mainActive, keyboard() != 0)) {
                if (!canTakeFocus(v, false)) {
                    imeRequest.drop();
                    cancelImeRetry();
                    imeAwaited = false;
                } else {
                    if (imeLog()) log("ime: resuming unconfirmed show after window focus regained");
                    imeRequest.consumeRetry();
                    startInput(v, imm, false, true);
                    imeRequest.ask(port(v, imm));
                }
            }
            log("IME owed: " + (!owed ? "none" : imeRequest.owed() ? "waiting" : "show"));
        });
    }

    static InputMethodManager imm(MBView v) {
        Context ctx = v.getContext();
        if (android.os.Build.VERSION.SDK_INT >= 30) {
            android.view.Display viewDisplay = v.getDisplay();
            if (viewDisplay != null) {
                android.view.Display ctxDisplay = null;
                try {
                    ctxDisplay = ctx.getDisplay();
                } catch (UnsupportedOperationException ignored) {}
                if (ctxDisplay == null || ctxDisplay.getDisplayId() != viewDisplay.getDisplayId()) {
                    ctx = ctx.createDisplayContext(viewDisplay);
                }
            }
        }
        return (InputMethodManager) ctx.getSystemService(Context.INPUT_METHOD_SERVICE);
    }

    /** Whether what the input method types reaches the app: the view served, by a connection of its own still live. */
    private static boolean imeConnected(MBView v, InputMethodManager imm) {
        // (isActive also has the input method take up the view focused now, where it had not yet)
        return imm.isActive(v) && imm.isAcceptingText() && v.hasLiveInputConnection();
    }

    @SuppressWarnings("deprecation")
    private static void notifyViewClicked(MBView v, InputMethodManager imm) {
        if (v.hasWindowFocus()) imm.viewClicked(v);
    }

    private static boolean canTakeFocus(MBView v, boolean allowStealEditor) {
        android.view.View has = v.getRootView().findFocus();
        boolean elsewhere = has != null && has != v;
        return allowStealEditor || ImeRequest.takesFocus(elsewhere, elsewhere && has.onCheckIsTextEditor());
    }

    /**
     * Starts input on the host view. When {@code allowStealEditor} is false, yields if another editor
     * view (such as an embedded page field) currently owns focus. When {@code MBView} already holds View
     * focus but is not actively served by {@code InputMethodManager}, cycles focus once so Android's
     * {@code ImeFocusController} re-registers it as the served view before restarting input; if the
     * window root itself remained detached, triggers a one-frame window-level IME focus rebind.
     */
    private static boolean startInput(MBView v, InputMethodManager imm, boolean allowStealEditor, boolean forceRestart) {
        if (!canTakeFocus(v, allowStealEditor)) return false;
        android.view.View has = v.getRootView().findFocus();
        boolean reacquired = false;
        if (has != v) {
            v.requestFocus();
            reacquired = true;
        } else if (ImeRequest.shouldReacquireFocusForIme(true, v.hasWindowFocus(), imm.isActive(v))) {
            v.reacquireFocusForIme();
            reacquired = true;
        }
        boolean active = imm.isActive(v);
        if (!active || !v.hasLiveInputConnection() || (forceRestart && !reacquired)) {
            imm.restartInput(v);
        }
        boolean activeAfter = imm.isActive(v);
        MainActivity aAct = activity;
        if (imeRequest.canRebindWindowImeFocus(
                v.viewGen, imeSession.mainSession, v.isFocused(), v.hasWindowFocus(),
                activeAfter, aAct != null && aAct.isRebindingWindowImeFocus())) {
            imeRequest.consumeWindowRebind();
            if (imeLog()) log("ime: window root detached; triggering one-frame IME focus rebind");
            if (aAct != null) aAct.rebindWindowImeFocus(v);
        }
        return true;
    }

    private static ImeRequest.Port port(MBView v, InputMethodManager imm) {
        return new ImeRequest.Port() {
            @Override public boolean windowFocused() { return v.hasWindowFocus(); }
            @Override public boolean show() { return imm.showSoftInput(v, 0); }
        };
    }

    /** What is owed asked for now, where it can be. */
    private static void showOwedIme() {
        MBView v = view;
        if (v == null || !imeRequest.owed()) return;
        if (!imeRequest.owedFor(v.viewGen, imeSession.mainSession) || !canTakeFocus(v, false)) {
            imeRequest.drop();
            cancelImeRetry();
            imeAwaited = false;
            return;
        }
        InputMethodManager imm = imm(v);
        if (imm == null) return;
        imeRequest.ask(port(v, imm));
    }

    /** A connection made (MBView.onCreateInputConnection): the view is served from here on, what waited on it asked. */
    static void inputConnected() {
        if (!imeRequest.owed()) return;
        main.post(() -> {
            MBView v = view;
            boolean owed = v != null && imeRequest.owedFor(v.viewGen, imeSession.mainSession);
            showOwedIme();
            if (owed && !imeRequest.owed()) log("IME owed: show");
        });
    }

    /** The input method started on the view, the keyboard wanted first (a tap with it away, a view made anew). */
    private static void startAndShow(MBView v, InputMethodManager imm, boolean allowStealEditor, boolean fromTap) {
        if (!canTakeFocus(v, allowStealEditor)) {
            imeRequest.drop();
            cancelImeRetry();
            imeAwaited = false;
            return;
        }
        v.imeMovingStarted();
        imeAwaited = true;
        imeRequest.beginShow(v.viewGen, imeSession.mainSession);
        startInput(v, imm, allowStealEditor, true);
        if (fromTap) notifyViewClicked(v, imm);
        imeRequest.ask(port(v, imm));
        scheduleImeRetry(v);
    }

    static void requestFrame() {
        if (view != null) view.wantFrame();
    }

    /** A post told on the app's thread and not taken there yet (posted). */
    private static final java.util.concurrent.atomic.AtomicBoolean postedOwed = new java.util.concurrent.atomic.AtomicBoolean();

    /**
     * Something posted for the app's next frame (post.h's mb_post, android_host.c mb_post_wake: any thread): the app
     * told on its thread, between frames (Native.posted), once until it has taken what came; it takes what changes
     * only signals then, and asks for a frame only where something is left for one (ui's messages_between). A core's
     * message that changes nothing drawn (a remote screen's acknowledgement, its pointer's move) builds nothing.
     */
    static void posted() {
        MBView v = view;
        if (v == null) return;
        if (!postedOwed.compareAndSet(false, true)) return;
        MBView.onApp(() -> {
            postedOwed.set(false);
            Native.posted();
        });
    }

    /**
     * The frame `ms` after the one being built (its time, the vsync's), else after now: drawn at the first vsync at or
     * past it (MBView.wakeAt), asked for two display frames before.
     */
    static void wakeAfter(double ms) {
        scheduleWake(view, ms, false);
    }

    static void scheduleWake(MBView v, double ms, boolean pacedOnly) {
        if (v == null) return;
        double base = v.buildingFor >= 0 ? v.buildingFor : System.nanoTime() / 1e6;
        double at = base + ms;
        FramePacer.WakeReq req = v.scheduleWakeReq(at, pacedOnly);
        if (req == null) return;
        double lead = at - System.nanoTime() / 1e6 - 2 * v.framePeriodMs();
        main.postDelayed(() -> v.wakeAt(req), (long) Math.max(0, lead));
    }

    /**
     * A frame for what moves on by the clock that needs only {@code hz} frames a second (android_host.c
     * mb_host_frames_paced, the app's thread, in the frame): MBView's (framesPaced); whether it paces it.
     */
    static boolean framesPaced(double hz) {
        MBView v = view;
        return v != null && v.framesPaced(hz);
    }

    /** Begins host-driven slide frames on the GL thread for native generation {@code gen}; false rejects and wakes app. */
    static boolean startDrive(long gen) {
        MBView v = view;
        return v != null && v.startDrive(gen);
    }

    /** The display's refresh rate in Hz (@hostapi.display_hz; 0: unknown). */
    static double displayHz() {
        MBView v = view;
        if (v == null) return 0.0;
        double periodMs = v.framePeriodMs();
        return periodMs > 0.0 ? 1000.0 / periodMs : 0.0;
    }

    /** The input method's edits sent to the app (MBView.MBInput.edited, main thread) and taken by it (its thread). */
    static int imeSent;
    static volatile int imeTaken;
    /** Authoritative causal edit epoch on the app thread (0: unfocused, >0: editor, <0: key catcher). */
    static volatile int appImeEpoch;
    private static boolean appPendingLetGo;
    private static boolean lastActive, lastCatching;
    private static int lastImeAction, lastSession, lastViewGen, lastSelStart, lastSelEnd, lastTaken, lastLifts;
    private static String lastText = "";

    static void imeFieldSession(int epoch) {
        appImeEpoch = epoch;
    }

    static void imeLetGo() {
        appPendingLetGo = true;
    }

    static void setIme(boolean active, double x, double y, double w, double h,
                       String text, int a, int b) {
        final boolean letGo = appPendingLetGo;
        appPendingLetGo = false;
        final int taken = imeTaken;
        final int liftsNow = lifts;
        final int viewGen = appHandledViewGen;
        final boolean catching = active && Device.catching;
        final int action = active ? Device.imeAction : 0;
        final int session = active ? appImeEpoch : 0;
        final String safeText = (!active || catching || text == null) ? "" : text;
        final int sa = (!active || catching) ? 0 : a;
        final int sb = (!active || catching) ? 0 : b;
        if (!active && !lastActive && !letGo && lastSession == 0 && lastImeAction == 0 && !lastCatching
                && viewGen == lastViewGen) {
            lastTaken = taken;
            lastLifts = liftsNow;
            return;
        }
        if (active == lastActive && catching == lastCatching && action == lastImeAction
                && session == lastSession && viewGen == lastViewGen && !letGo
                && liftsNow == lastLifts && taken == lastTaken
                && sa == lastSelStart && sb == lastSelEnd && java.util.Objects.equals(safeText, lastText)) {
            return;
        }
        boolean wasActive = lastActive;
        lastActive = active;
        lastCatching = catching;
        lastImeAction = action;
        lastSession = session;
        lastViewGen = viewGen;
        lastText = safeText;
        lastSelStart = sa;
        lastSelEnd = sb;
        lastTaken = taken;
        lastLifts = liftsNow;
        imeActive = active;
        if (active != wasActive) imeAwaited = active;
        final ImeSession.Snapshot snap = new ImeSession.Snapshot(
                active, catching, action, session, letGo, safeText, sa, sb, taken, viewGen
        );
        main.post(() -> {
            if (imeSession.isStaleViewSnapshot(snap)) return;
            MBView v = view;
            MainActivity aAct = activity;
            if (aAct != null) aAct.syncImeInsetsFromRoot();
            boolean lifted = lifts != liftsSeen;
            liftsSeen = lifts;
            boolean hasEditorConn = v != null && v.input != null && !v.input.isStale();
            boolean editableDiffers = hasEditorConn && !v.input.matchesAppState(snap.text, snap.selStart, snap.selEnd);
            boolean editableCleared = editableDiffers && snap.text.isEmpty() && !v.input.saidText.isEmpty();
            boolean preserveLocalOnActionChange = false;
            if (hasEditorConn && imeSession.willRestartSameEpochEditorForActionChange(snap)
                    && (imeSession.isInFlightInEpoch(imeSent, snap.taken) || v.input.hasOpenBatchOrComposing())) {
                preserveLocalOnActionChange = true;
                v.input.flushForReconnect(imeSession);
            }
            ImeSession.Decision d = imeSession.apply(
                    snap, imeSent, hasEditorConn, editableDiffers, editableCleared,
                    preserveLocalOnActionChange, lifted, imeVisible
            );
            if (d.invalidateConnection && v != null) {
                v.invalidateInputConnections();
                v.dismissStaleFieldTextMenu(imeSession.mainSession);
            }
            if (d.syncEditableInPlace && v != null && v.input != null) {
                v.input.acceptAppEdit(snap.text, snap.selStart, snap.selEnd);
            }
            if (v == null || aAct == null) return;
            if (d.action != ImeSession.Action.SHOW_KEYBOARD && !d.retryShowOnTap
                    && imeRequest.dropIfTargetChanged(v.viewGen, imeSession.mainSession)) {
                cancelImeRetry();
                imeAwaited = false;
            }
            InputMethodManager imm = imm(v);
            if (imm == null) return;
            boolean tappedAway = ImeRequest.retryOnTap(lifted, imeVisible);
            switch (d.action) {
                case SHOW_KEYBOARD:
                    startAndShow(v, imm, true, lifted);
                    break;
                case HIDE_KEYBOARD:
                    imeRequest.drop();
                    cancelImeRetry();
                    imeAwaited = false;
                    if (imeVisible) v.imeMovingStarted();
                    imm.hideSoftInputFromWindow(v.getWindowToken(), 0);
                    break;
                case RESTART_INPUT:
                    // (a view made anew has no focus yet: with none, it is not served and nothing starts)
                    if (d.retryShowOnTap) startAndShow(v, imm, false, lifted);
                    else startInput(v, imm, false, true);
                    break;
                case UPDATE_SELECTION:
                    if (imeLog()) log("ime: updateSelection " + snap.selStart + "," + snap.selEnd + " (the app's)");
                    imm.updateSelection(v, snap.selStart, snap.selEnd, -1, -1);
                    if (d.retryShowOnTap) startAndShow(v, imm, false, lifted);
                    else if (lifted && imeSession.needsReconnect(imeConnected(v, imm), tappedAway)) startInput(v, imm, false, true);
                    break;
                case NONE:
                    if (d.retryShowOnTap) startAndShow(v, imm, false, lifted);
                    else if (lifted && imeSession.needsReconnect(imeConnected(v, imm), tappedAway)) startInput(v, imm, false, true);
                    break;
            }
        });
    }

    /**
     * The system's floating text menu over a field's words (@hostapi.text_menu: ActionMode.TYPE_FLOATING), at the
     * rectangle given in dp, offering what {@code can} says (1 cut, 2 copy, 4 paste, 8 select all); or put away.
     */
    static void textMenu(boolean shown, double x, double y, double w, double h, int can) {
        final boolean isStatic = (can & 128) != 0;
        final int menuCan = can & 127;
        final int targetEpoch = (shown && !isStatic) ? appImeEpoch : 0;
        final int vgen = appHandledViewGen;
        main.post(() -> {
            MBView v = view;
            if (v != null && v.viewGen == vgen) v.textMenu(shown, x, y, w, h, menuCan, targetEpoch);
        });
    }

    /**
     * The words of the app's own items of that menu, a line each in their order (@hostapi.text_menu_own), offered where
     * its {@code can} says 64, after the system's; the k-th chosen, the key 60 + k (8 at most). Said before the menu
     * that offers them (posted in the same order).
     */
    static void textMenuOwn(String words) {
        main.post(() -> {
            if (view != null) view.textMenuOwn = words.isEmpty() ? new String[0] : words.split("\n", 8);
        });
    }

    /** Words on the clipboard (@hostapi.clipboard_set): as clipboardSetResult, its answer not asked. */
    static void clipboardSet(String s) {
        clipboardSetResult(s);
    }

    /**
     * Words on the clipboard, and whether the clipboard service took them (@hostapi.clipboard_set_then): set here, on
     * the app's thread (one call to the system's service), not posted, so its answer is known. Rejects unfocused writes
     * and tags ClipDescription extras with a process-unique write ID (`PLAIN_WRITE_ID_EXTRA`, distinct from
     * `SECRET_WRITE_ID_EXTRA` so plain clips are never cleared by secret expiry) and verifies `getPrimaryClipDescription()`
     * immediately after `setPrimaryClip` so silent AppOps refusals return false.
     */
    static boolean clipboardSetResult(String s) {
        if (s == null) return false;
        return clipboardPut(s, null);
    }

    /**
     * Words on the clipboard with their HTML (@hostapi.clipboard_set_html_then): one clip carrying the plain text and,
     * when there is any, `text/html` (`ClipData.newHtmlText`), so apps that paste rich text take the HTML and the
     * rest the words. False when both are empty, or as clipboardSetResult.
     */
    static boolean clipboardSetHtmlResult(String text, String html) {
        String t = text != null ? text : "";
        boolean hasHtml = html != null && !html.isEmpty();
        if (t.isEmpty() && !hasHtml) return false;
        return clipboardPut(t, hasHtml ? html : null);
    }

    /** One clip on the clipboard (plain text, with `text/html` when html is not null), checked as clipboardSetResult. */
    private static boolean clipboardPut(String text, String html) {
        MainActivity a = activity;
        if (a == null) return false;
        if (a.getWindow() != null && !a.hasWindowFocus()) return false;
        // (a PNG still being kept from a copy before this one is not put there after it: Device.clipSet)
        Device.noteClipboardWrite();
        try {
            ClipboardManager cm = (ClipboardManager) a.getApplicationContext().getSystemService(Context.CLIPBOARD_SERVICE);
            if (cm == null) return false;
            synchronized (secretLock) {
                String writeId = SECRET_PROC_PREFIX + (++secretWriteGen);
                ClipData clip = html != null ? ClipData.newHtmlText("text", text, html) : ClipData.newPlainText("text", text);
                android.os.PersistableBundle extras = new android.os.PersistableBundle();
                extras.putString(PLAIN_WRITE_ID_EXTRA, writeId);
                clip.getDescription().setExtras(extras);
                cm.setPrimaryClip(clip);
                // Do not clear protectedSecretId here: plain clips carry PLAIN_WRITE_ID_EXTRA (not
                // SECRET_WRITE_ID_EXTRA), so a successful plain write is already distinguished on expiry while a
                // silently refused plain write leaves secret expiry intact.
                android.content.ClipDescription checkDesc = cm.getPrimaryClipDescription();
                if (checkDesc == null) return false;
                android.os.PersistableBundle descExtras = checkDesc.getExtras();
                String gotId = descExtras != null ? descExtras.getString(PLAIN_WRITE_ID_EXTRA, null) : null;
                return writeId.equals(gotId);
            }
        } catch (RuntimeException e) {
            log("clipboard: not set: " + e);
            return false;
        }
    }

    /**
     * Guard and O(1) zero-plaintext secret clipboard identity state:
     * Every secret write from this process tags its ClipDescription with `SECRET_PROC_ID + ":" + gen`.
     * - `protectedSecretId`: the single confirmed secret from this process that is currently protected (either an
     *   unexpired timed secret with `protectedTimed == true`, or a confirmed `clearMs <= 0` secret).
     * - `secretClearPending`: lightweight retry flag; when `retryDueSecretClear()` observes any clip tagged with
     *   `SECRET_PROC_PREFIX` that is NOT `protectedSecretId` (i.e. expired or read-unconfirmed from this process),
     *   it clears that clip without storing any historical plaintexts or losing earlier unconfirmed writes.
     */
    static final Object secretLock = new Object();
    private static final String PLAIN_WRITE_ID_EXTRA = "dev.invar.plain_write_id";
    private static final String SECRET_WRITE_ID_EXTRA = "dev.invar.secret_write_id";
    private static final String SECRET_PROC_PREFIX = java.util.UUID.randomUUID().toString() + ":";
    static String protectedSecretId;
    static boolean protectedTimed;
    static long secretWriteGen;
    static volatile boolean secretClearPending;

    private static String clipDescSecretId(android.content.ClipDescription desc) {
        if (desc == null) return null;
        android.os.PersistableBundle extras = desc.getExtras();
        String gotId = extras != null ? extras.getString(SECRET_WRITE_ID_EXTRA, null) : null;
        return (gotId != null && gotId.startsWith(SECRET_PROC_PREFIX)) ? gotId : null;
    }

    private static String clipSecretId(ClipData c) {
        if (c == null || c.getItemCount() == 0) return null;
        return clipDescSecretId(c.getDescription());
    }

    private static boolean clipMatchesSecret(ClipData c, String expectedText, String expectedId) {
        if (c == null || c.getItemCount() == 0 || expectedText == null || expectedId == null) return false;
        CharSequence text = c.getItemAt(0).getText();
        if (text == null || !expectedText.equals(text.toString())) return false;
        return expectedId.equals(clipSecretId(c));
    }

    /**
     * A secret on the clipboard, and whether the clipboard service took it (@hostapi.clipboard_set_secret_then):
     * marked sensitive (Android 13+ masks its preview via EXTRA_IS_SENSITIVE) and tagged with a process-unique
     * per-write ID so silent AppOps refusals (even for identical text or across process restarts) are detected.
     * Checks ClipDescription first so a silent refusal over another app's clip never reads foreign full data;
     * rejects unfocused writes before touching the clipboard; if immediate read-back is denied, arms
     * `secretClearPending` without storing plaintext or disturbing `protectedSecretId`, and returns false.
     */
    static boolean clipboardSecretResult(String s, double clearMs) {
        MainActivity a = activity;
        if (a == null || s == null) return false;
        if (a.getWindow() != null && !a.hasWindowFocus()) return false;
        // (as clipboardSetResult: a PNG still being kept from a copy before this one is not put there after it)
        Device.noteClipboardWrite();
        try {
            ClipboardManager cm = (ClipboardManager) a.getApplicationContext().getSystemService(Context.CLIPBOARD_SERVICE);
            if (cm == null) return false;
            synchronized (secretLock) {
                String writeId = SECRET_PROC_PREFIX + (++secretWriteGen);
                ClipData clip = ClipData.newPlainText("text", s);
                android.os.PersistableBundle extras = new android.os.PersistableBundle();
                extras.putBoolean("android.content.extra.IS_SENSITIVE", true);
                extras.putString(SECRET_WRITE_ID_EXTRA, writeId);
                clip.getDescription().setExtras(extras);
                cm.setPrimaryClip(clip);
                // Inspect ClipDescription first (does not trigger Android 12+ clipboard-access toast on foreign clips).
                android.content.ClipDescription checkDesc;
                try {
                    checkDesc = cm.getPrimaryClipDescription();
                } catch (RuntimeException readErr) {
                    secretClearPending = true;
                    return false;
                }
                if (checkDesc == null) {
                    secretClearPending = true;
                    return false;
                }
                if (!writeId.equals(clipDescSecretId(checkDesc))) return false;
                android.os.PersistableBundle descExtras = checkDesc.getExtras();
                if (descExtras == null || !descExtras.getBoolean("android.content.extra.IS_SENSITIVE", false)) {
                    return false;
                }
                ClipData check;
                try {
                    check = cm.getPrimaryClip();
                } catch (RuntimeException readErr) {
                    secretClearPending = true;
                    return false;
                }
                if (check == null) {
                    secretClearPending = true;
                    return false;
                }
                if (!clipMatchesSecret(check, s, writeId)) return false;
                protectedSecretId = writeId;
                protectedTimed = clearMs > 0;
                secretClearPending = false;
            }
            return true;
        } catch (RuntimeException e) {
            log("clipboard: secret not set: " + e);
            return false;
        }
    }

    /**
     * A secret on the clipboard (@hostapi.clipboard_set_secret): delegates synchronously to clipboardSecretResult.
     */
    static void clipboardSecret(String s, double clearMs) {
        clipboardSecretResult(s, clearMs);
    }

    /**
     * Clears any clipboard item written by this process (`SECRET_PROC_PREFIX`) that is no longer protected by
     * `protectedSecretId` (i.e. expired or unconfirmed). Uses `getPrimaryClipDescription()` (never full-data
     * `getPrimaryClip()`) so returning to the app after clearing never triggers Android 12+ clipboard-access toasts
     * on another app's clip. Note that Android has no cross-process atomic check-and-clear API, so an external app
     * writing in the narrow window between `getPrimaryClipDescription()` and `clearPrimaryClip()` can be cleared.
     * Whenever `getPrimaryClipDescription()` returns `null` (before OR after `clearPrimaryClip()`) or throws, retains
     * `secretClearPending = true` because AOSP returns `null` on read AppOps denial even while focused.
     */
    private static void retryDueSecretClear() {
        MainActivity a = activity;
        synchronized (secretLock) {
            if (!secretClearPending || a == null) return;
            ClipboardManager cm = (ClipboardManager) a.getApplicationContext().getSystemService(Context.CLIPBOARD_SERVICE);
            if (cm == null) return;
            android.content.ClipDescription desc;
            try {
                desc = cm.getPrimaryClipDescription();
            } catch (RuntimeException e) {
                secretClearPending = true;
                return;
            }
            if (desc == null) {
                // Indistinguishable from AppOps read denial: retain lightweight retry flag.
                secretClearPending = true;
                return;
            }
            String gotId = clipDescSecretId(desc);
            if (gotId == null || gotId.equals(protectedSecretId)) {
                // Clipboard holds another app's/plain clip or our still-protected secret: nothing due to clear.
                secretClearPending = false;
                return;
            }
            try {
                cm.clearPrimaryClip();
                android.content.ClipDescription after = cm.getPrimaryClipDescription();
                if (after == null || gotId.equals(clipDescSecretId(after))) {
                    // Post-clear metadata read returned null (cannot distinguish cleared vs read-denied after silent
                    // ignore) or still holds the same secret ID (clearPrimaryClip silently ignored): keep retry.
                    secretClearPending = true;
                    return;
                }
            } catch (RuntimeException e) {
                log("clipboard: not cleared: " + e);
                secretClearPending = true;
                return;
            }
            secretClearPending = false;
        }
    }

    /**
     * The last timed secret copied taken off (@hostapi.clipboard_secret_off) only if the clipboard still holds an
     * unprotected secret from this process (never wiping a newer clip or an unexpired protected secret).
     */
    static void clipboardSecretOff() {
        synchronized (secretLock) {
            if (protectedTimed) {
                protectedSecretId = null;
                protectedTimed = false;
                secretClearPending = true;
            }
        }
        retryDueSecretClear();
    }

    private static final WordCache wordCache = new WordCache(locale -> {
        final android.icu.text.BreakIterator words = android.icu.text.BreakIterator.getWordInstance(locale);
        return new WordCache.Backend() {
            @Override public void setText(String text) { words.setText(text); }
            @Override public int following(int off) { return words.following(off); }
            @Override public int next() { return words.next(); }
            @Override public int previous() { return words.previous(); }
            @Override public int ruleStatus() { return words.getRuleStatus(); }
            @Override public boolean isWord(int status) { return status >= android.icu.text.BreakIterator.WORD_NUMBER; }
            @Override public int done() { return android.icu.text.BreakIterator.DONE; }
        };
    });

    /**
     * The word of `text` around `off` as the system finds words (ICU's BreakIterator, as Compose's text and the
     * app's word-level picker: a dictionary's words in Chinese and Japanese): start × 2³² + end, or -1 when `off` is in
     * no word (a space, a mark).
     */
    static double wordAt(String text, int off) {
        return wordCache.wordAt(text, off, java.util.Locale.getDefault());
    }

    static volatile Context urlAppCtx;

    static final UrlLaunchQueue urlLaunchQueue = new UrlLaunchQueue(new UrlLaunchQueue.Ops() {
        @Override
        public boolean launch(
                boolean customTab, String url, Runnable onFailed, java.util.function.BooleanSupplier stillWanted) {
            return launchUrlOnWorker(customTab, url, onFailed, stillWanted, null);
        }

        @Override
        public boolean launch(
                boolean customTab,
                String url,
                Runnable onFailed,
                java.util.function.BooleanSupplier stillWanted,
                Runnable onCustomTabLaunched) {
            return launchUrlOnWorker(customTab, url, onFailed, stillWanted, onCustomTabLaunched);
        }

        @Override
        public void onFailure(Runnable onFailed) {
            if (onFailed != null) main.post(onFailed);
        }

        @Override
        public void logError(String msg, Throwable error) {
            log(msg + ": " + error.getClass().getSimpleName());
        }
    });

    /**
     * Reports an async external URL / Custom Tab launch failure back to the app, and which one it was as the log says it
     * (UrlParts.said): never the whole URL, which system events must not hold.
     */
    static void notifyUrlOpenFailed(String url) {
        Native.post("system", UrlParts.failed(url));
        requestFrame();
    }

    /**
     * A URL handed to the system (ACTION_VIEW: the browser, or the app that takes such links), from a task of its own;
     * false when invalid, no activity is present, or the async launch queue is full.
     */
    static boolean openUrl(String url) {
        return openUrlAsync(url, () -> notifyUrlOpenFailed(url), null);
    }

    static boolean openUrlAsync(String url, Runnable onFailed, java.util.function.BooleanSupplier stillWanted) {
        MainActivity a = activity;
        if (a == null || url == null || url.isEmpty()) return false;
        urlAppCtx = a.getApplicationContext();
        return urlLaunchQueue.enqueue(false, url, onFailed, stillWanted);
    }

    static boolean openCustomTab(
            String url,
            Runnable onFailed,
            java.util.function.BooleanSupplier stillWanted,
            Runnable onCustomTabLaunched) {
        MainActivity a = activity;
        if (a == null || url == null || url.isEmpty()) return false;
        urlAppCtx = a.getApplicationContext();
        return urlLaunchQueue.enqueue(true, url, onFailed, stillWanted, onCustomTabLaunched);
    }

    private static void postNonWebUrl(
            Context appCtx,
            String url,
            android.net.Uri uri,
            Runnable onFailed,
            java.util.function.BooleanSupplier stillWanted) {
        android.content.Intent i = new android.content.Intent(android.content.Intent.ACTION_VIEW, uri);
        i.addCategory(android.content.Intent.CATEGORY_BROWSABLE);
        i.addFlags(android.content.Intent.FLAG_ACTIVITY_NEW_TASK);
        main.post(() -> {
            if (stillWanted != null && !stillWanted.getAsBoolean()) return;
            Context target = launchContext(appCtx);
            try {
                target.startActivity(i);
                log("open-url: " + said(url));
            } catch (android.content.ActivityNotFoundException | SecurityException e) {
                log("open-url: nothing takes " + said(url));
                if (onFailed != null) onFailed.run();
            }
        });
    }

    private static boolean launchUrlOnWorker(
            boolean customTab,
            String url,
            Runnable onFailed,
            java.util.function.BooleanSupplier stillWanted,
            Runnable onCustomTabLaunched) {
        Context appCtx = urlAppCtx;
        if (appCtx == null) return false;
        android.net.Uri uri = android.net.Uri.parse(url);
        String webScheme = UrlOpener.webScheme(uri.getScheme());
        if (customTab && webScheme != null) {
            android.net.Uri norm = uri.normalizeScheme();
            android.content.Intent view = new android.content.Intent(android.content.Intent.ACTION_VIEW, norm);
            view.addCategory(android.content.Intent.CATEGORY_BROWSABLE);
            String customTabsPkg = null;
            try {
                android.content.pm.PackageManager pm = appCtx.getPackageManager();
                java.util.List<String> matched = queryPackages(appCtx, pm, view);
                java.util.List<String> ctServices = queryCustomTabsServicePackages(pm);
                android.content.Intent probe = new android.content.Intent(
                        android.content.Intent.ACTION_VIEW,
                        android.net.Uri.parse(webScheme + "://example.invalid/"))
                        .addCategory(android.content.Intent.CATEGORY_BROWSABLE);
                android.content.pm.ResolveInfo def =
                        pm.resolveActivity(probe, android.content.pm.PackageManager.MATCH_DEFAULT_ONLY);
                String defPkg = def != null && def.activityInfo != null ? def.activityInfo.packageName : null;
                customTabsPkg = UrlOpener.pickCustomTabsPackage(
                        appCtx.getPackageName(), matched, ctServices, defPkg);
            } catch (RuntimeException e) {
                log("open-tab: " + e.getClass().getSimpleName());
                customTabsPkg = null;
            }
            if (stillWanted != null && !stillWanted.getAsBoolean()) return true;
            if (customTabsPkg != null) {
                view.setPackage(customTabsPkg);
                android.os.Bundle session = new android.os.Bundle();
                session.putBinder("android.support.customtabs.extra.SESSION", null);
                view.putExtras(session);
                view.putExtra("android.support.customtabs.extra.TITLE_VISIBILITY", 1);
                main.post(() -> {
                    if (stillWanted != null && !stillWanted.getAsBoolean()) return;
                    MainActivity cur = activity;
                    if (cur != null && !cur.isFinishing() && !cur.isDestroyed()) {
                        try {
                            cur.startActivity(view);
                            if (onCustomTabLaunched != null) onCustomTabLaunched.run();
                            log("open-tab: " + said(url));
                            return;
                        } catch (android.content.ActivityNotFoundException | SecurityException ignored) {
                        }
                    }
                    if (!openUrlAsync(url, onFailed, stillWanted) && onFailed != null) {
                        onFailed.run();
                    }
                });
                return true;
            }
        }
        if (webScheme == null) {
            postNonWebUrl(appCtx, url, uri, onFailed, stillWanted);
            return true;
        }
        android.net.Uri norm = uri.normalizeScheme();
        android.content.Intent base = new android.content.Intent(android.content.Intent.ACTION_VIEW, norm)
                .addCategory(android.content.Intent.CATEGORY_BROWSABLE)
                .addFlags(android.content.Intent.FLAG_ACTIVITY_NEW_TASK);
        UrlOpener.Plan plan;
        try {
            plan = planWebUrl(appCtx, webScheme, base);
        } catch (RuntimeException e) {
            log("open-url: " + e.getClass().getSimpleName());
            return false;
        }
        if (stillWanted != null && !stillWanted.getAsBoolean()) return true;
        if (plan.kind == UrlOpener.Kind.NONE) {
            log("open-url: nothing takes " + said(url));
            return false;
        }
        final Context ctx = appCtx;
        main.post(() -> {
            if (stillWanted != null && !stillWanted.getAsBoolean()) return;
            launchWebPlan(ctx, url, base, plan, onFailed);
        });
        return true;
    }

    private static Context launchContext(Context appCtx) {
        MainActivity cur = activity;
        if (cur != null && !cur.isFinishing() && !cur.isDestroyed()) return cur;
        return appCtx;
    }

    private static UrlOpener.Plan planWebUrl(Context ctx, String webScheme, android.content.Intent base) {
        android.content.pm.PackageManager pm = ctx.getPackageManager();
        java.util.List<String> matched = queryPackages(ctx, pm, base);
        android.content.Intent probe = new android.content.Intent(
                android.content.Intent.ACTION_VIEW,
                android.net.Uri.parse(webScheme + "://example.invalid/"))
                .addCategory(android.content.Intent.CATEGORY_BROWSABLE);
        java.util.List<String> browsers = queryPackages(ctx, pm, probe);
        android.content.pm.ResolveInfo def = pm.resolveActivity(probe, android.content.pm.PackageManager.MATCH_DEFAULT_ONLY);
        String defPkg = def != null && def.activityInfo != null ? def.activityInfo.packageName : null;
        return UrlOpener.plan(ctx.getPackageName(), matched, browsers, defPkg, pkg -> linkHandlingAllowed(ctx, pkg));
    }

    private static java.util.List<String> queryCustomTabsServicePackages(android.content.pm.PackageManager pm) {
        android.content.Intent serviceIntent =
                new android.content.Intent("android.support.customtabs.action.CustomTabsService");
        java.util.List<android.content.pm.ResolveInfo> infos =
                pm.queryIntentServices(serviceIntent, android.content.pm.PackageManager.MATCH_ALL);
        java.util.List<String> out = new java.util.ArrayList<>(infos.size());
        for (android.content.pm.ResolveInfo ri : infos) {
            if (ri == null || ri.serviceInfo == null) continue;
            if (!ri.serviceInfo.enabled || !ri.serviceInfo.exported) continue;
            out.add(ri.serviceInfo.packageName);
        }
        return out;
    }

    private static java.util.List<String> queryPackages(
            Context ctx, android.content.pm.PackageManager pm, android.content.Intent intent) {
        java.util.List<android.content.pm.ResolveInfo> infos =
                pm.queryIntentActivities(intent, android.content.pm.PackageManager.MATCH_ALL);
        java.util.List<String> out = new java.util.ArrayList<>(infos.size());
        for (android.content.pm.ResolveInfo ri : infos) {
            if (ri == null || ri.activityInfo == null) continue;
            if (!ri.activityInfo.enabled || !ri.activityInfo.exported) continue;
            String perm = ri.activityInfo.permission;
            if (perm != null && !perm.isEmpty()
                    && ctx.checkSelfPermission(perm) != android.content.pm.PackageManager.PERMISSION_GRANTED) {
                continue;
            }
            out.add(ri.activityInfo.packageName);
        }
        return out;
    }

    private static boolean linkHandlingAllowed(Context c, String pkg) {
        if (android.os.Build.VERSION.SDK_INT < 31) return true;
        try {
            android.content.pm.verify.domain.DomainVerificationManager dvm =
                    c.getSystemService(android.content.pm.verify.domain.DomainVerificationManager.class);
            if (dvm == null) return true;
            android.content.pm.verify.domain.DomainVerificationUserState state =
                    dvm.getDomainVerificationUserState(pkg);
            return state == null || state.isLinkHandlingAllowed();
        } catch (Exception e) {
            return true;
        }
    }

    private static void launchWebPlan(
            Context appCtx, String url, android.content.Intent base, UrlOpener.Plan plan, Runnable onFailed) {
        Context target = launchContext(appCtx);
        if (plan.kind == UrlOpener.Kind.APP) {
            if (plan.tryVerifiedFirst) {
                try {
                    target.startActivity(new android.content.Intent(base)
                            .addFlags(android.content.Intent.FLAG_ACTIVITY_REQUIRE_NON_BROWSER));
                    log("open-url: " + said(url));
                    return;
                } catch (android.content.ActivityNotFoundException | SecurityException ignored) {
                }
            }
            if (startTargeted(target, base, plan.appPackages)) {
                log("open-url: " + said(url));
                return;
            }
        }
        if (!plan.browserPackages.isEmpty()) {
            if (startTargeted(target, base, plan.browserPackages)) {
                log("open-url: " + said(url));
            } else {
                log("open-url: nothing takes " + said(url));
                if (onFailed != null) onFailed.run();
            }
            return;
        }
        try {
            target.startActivity(base);
            log("open-url: " + said(url));
        } catch (android.content.ActivityNotFoundException | SecurityException e) {
            log("open-url: nothing takes " + said(url));
            if (onFailed != null) onFailed.run();
        }
    }

    private static boolean startTargeted(Context target, android.content.Intent base, java.util.List<String> packages) {
        if (packages.isEmpty()) return false;
        try {
            if (packages.size() == 1) {
                target.startActivity(new android.content.Intent(base).setPackage(packages.get(0)));
                return true;
            }
            android.content.Intent primary = new android.content.Intent(base).setPackage(packages.get(0));
            android.content.Intent[] rest = new android.content.Intent[packages.size() - 1];
            for (int i = 1; i < packages.size(); i++) {
                rest[i - 1] = new android.content.Intent(base).setPackage(packages.get(i));
            }
            android.content.Intent chooser = android.content.Intent.createChooser(primary, null)
                    .putExtra(android.content.Intent.EXTRA_INITIAL_INTENTS, rest)
                    .addFlags(android.content.Intent.FLAG_ACTIVITY_NEW_TASK);
            target.startActivity(chooser);
            return true;
        } catch (android.content.ActivityNotFoundException | SecurityException e) {
            return false;
        }
    }

    /**
     * The app over another app done (@hostapi.over_done, OverActivity): it ends, back to the app it was over; `openApp`, on
     * into the app's own activity (its task brought to the front) as it ends.
     */
    static void overDone(boolean openApp) {
        main.post(() -> {
            MainActivity a = activity;
            if (!(a instanceof OverActivity)) return;
            if (openApp) {
                a.startActivity(new android.content.Intent(a, MainActivity.class)
                        .addFlags(android.content.Intent.FLAG_ACTIVITY_NEW_TASK));
            }
            a.finish();
        });
    }

    /**
     * Whether the app takes back (a page to go back to): the process's, as the app's pages are, told only as it changes.
     * Each activity follows it as it comes to the front (MainActivity.onResume): one made again (the system remade it,
     * an OverActivity was the host meanwhile) took back from nothing it was told, and the system's back left the app
     * from a page with one to go back to.
     */
    static volatile boolean backWanted;

    static void backEnabled(boolean on) {
        backWanted = on;
        main.post(() -> { if (activity != null) activity.setBackEnabled(backWanted); });
    }

    /** What the log says of the address `url` handed to the system: UrlParts.said's. */
    static String said(String url) {
        return UrlParts.said(url);
    }

    public static void log(String s) {
        String msg = s != null ? s : "null";
        java.io.Writer f = logFile;
        if (f != null) {
            synchronized (Host.class) {
                try {
                    f.write(msg);
                    f.write('\n');
                    f.flush();
                } catch (java.io.IOException e) {
                    logFile = null;
                }
            }
        }
        Log.i("invar", msg);
    }

    /**
     * INVAR_LOG_FILE=NAME: the log also written, whole, to the app's files/NAME (a run's tape, INVAR_DRAW_LOG and
     * INVAR_TEXT_RECORD: thousands of lines that logcat's ring would drop), each line there before logcat has it.
     * Opened by MainActivity once the environment is set.
     */
    static volatile java.io.Writer logFile;

    static void openLogFile(Context c) {
        String name = Env.get("INVAR_LOG_FILE");
        if (name == null || name.isEmpty() || logFile != null) return;
        try {
            logFile = new java.io.BufferedWriter(new java.io.OutputStreamWriter(
                    new java.io.FileOutputStream(new java.io.File(c.getFilesDir(), name)), "UTF-8"));
        } catch (java.io.IOException e) {
            Log.i("invar", "INVAR_LOG_FILE " + name + ": " + e);
        }
    }

    static int benchMode() {
        return bench;
    }

    /** Whether the system's animations are off (its animator duration scale 0): motion reduced (src/ui/motion_anim.mbt).
     * Read from memory (inputCache), kept by a ContentObserver on the setting: no binder call per frame. */
    static int reduceMotion() {
        return inputCache.reduceMotion();
    }

    /** The animator duration scale setting followed (MainActivity.onCreate / onResume), once for the app. */
    private static volatile android.database.ContentObserver reduceMotionObserver;

    /** The animator duration scale read again and kept (a read that throws: 1, motion); a frame asked for as it changes. */
    static void syncReduceMotion(Context ctx) {
        if (ctx == null) return;
        Context app = ctx.getApplicationContext();
        if (app == null) app = ctx;
        float scale;
        try {
            scale = android.provider.Settings.Global.getFloat(app.getContentResolver(), android.provider.Settings.Global.ANIMATOR_DURATION_SCALE, 1f);
        } catch (RuntimeException e) {
            scale = 1f;
        }
        if (inputCache.updateReduceMotion(scale)) requestFrame();
    }

    /** The animator duration scale followed (a ContentObserver, on the main thread, registered once) and read now
     * (main thread only: MainActivity.onCreate / onResume; a registration that failed is tried again at the next). */
    static void attachReduceMotion(Context ctx) {
        if (ctx == null) return;
        Context c = ctx.getApplicationContext();
        final Context app = c != null ? c : ctx;
        if (reduceMotionObserver == null) {
            android.database.ContentObserver o = new android.database.ContentObserver(main) {
                @Override public void onChange(boolean self) {
                    syncReduceMotion(app);
                }
            };
            try {
                app.getContentResolver().registerContentObserver(
                        android.provider.Settings.Global.getUriFor(android.provider.Settings.Global.ANIMATOR_DURATION_SCALE), false, o);
                reduceMotionObserver = o;
            } catch (RuntimeException e) {
                log("animator duration scale: " + e);
            }
        }
        syncReduceMotion(app);
    }

    /** Whether the system asks for more contrast (@hostapi.increase_contrast): its colour contrast, from Android 14 on, at
     * medium or high. Read from memory (inputCache), kept by the system's listener: no binder call per frame. */
    static int increaseContrast() {
        return inputCache.increaseContrast();
    }

    /** Whether the system's colour contrast is followed (attachContrast). */
    private static boolean contrastFollowed;

    /** The system's colour contrast followed (told on the main thread, registered once) and read now (main thread only:
     * MainActivity.onCreate / onResume; a registration that failed is tried again at the next). */
    static void attachContrast(Context ctx) {
        if (ctx == null || android.os.Build.VERSION.SDK_INT < 34) return;
        Context c = ctx.getApplicationContext();
        try {
            android.app.UiModeManager ui = (c != null ? c : ctx).getSystemService(android.app.UiModeManager.class);
            if (ui == null) return;
            if (!contrastFollowed) {
                ui.addContrastChangeListener(main::post, level -> {
                    if (inputCache.updateContrast(level)) requestFrame();
                });
                contrastFollowed = true;
            }
            if (inputCache.updateContrast(ui.getContrast())) requestFrame();
        } catch (RuntimeException e) {
            log("colour contrast: " + e);
        }
    }

    /**
     * A scripted run's input (src/ui/drive.mbt, from the app's thread), sent as an input method sends it: committed
     * words, composed words, Enter and backspace through the view's InputConnection, a paste as KEYCODE_PASTE (the
     * clipboard read there). 0 for what has no path here (4, the window's picture: adb's screencap takes it).
     */
    static int drive(int kind, String text) {
        // a notification of the app's, tapped (6), looked for (7), or confirmed absent (14) (Notices.drive)
        if (kind == 6 || kind == 7 || kind == 14) return Notices.drive(kind, text);
        // input to the screen measured (Latency)
        if (kind == 12) return Latency.start(text);
        if (kind == 4 || kind > 5) return 0;
        main.post(() -> {
            MBView v = view;
            if (v == null) return;
            android.view.inputmethod.InputConnection ic = Script.ic(v);
            if (ic == null) return;
            switch (kind) {
                case 0: ic.commitText(text, 1); break;
                case 1: ic.setComposingText(text, 1); break;
                case 2:
                    ic.sendKeyEvent(new android.view.KeyEvent(android.view.KeyEvent.ACTION_DOWN, android.view.KeyEvent.KEYCODE_ENTER));
                    break;
                case 3:
                    v.dispatchKeyEvent(new android.view.KeyEvent(android.view.KeyEvent.ACTION_DOWN, android.view.KeyEvent.KEYCODE_PASTE));
                    break;
                case 5: ic.deleteSurroundingText(1, 0); break;
            }
        });
        return 1;
    }

    static void exit(int code) {
        main.post(() -> {
            activity.finishAndRemoveTask();
            System.exit(code);
        });
    }

    /** Whether java.nio knows `name` (charset.mbt). */
    static boolean charsetKnown(String name) {
        try {
            return java.nio.charset.Charset.isSupported(name);
        } catch (Exception e) {
            return false;
        }
    }

    /** `data` decoded as `name`, a byte it cannot map U+FFFD (charset.mbt). */
    static String charsetDecode(byte[] data, String name) {
        try {
            return new String(data, java.nio.charset.Charset.forName(name));
        } catch (Exception e) {
            return "";
        }
    }
}
