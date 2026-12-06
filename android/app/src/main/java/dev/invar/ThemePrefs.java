package dev.invar;

/**
 * Where the host keeps the theme the person chose (Host.cachedThemePref, Host.saveThemePref): {@link #PREFS}, and before
 * this host's name was its own, {@link #LEGACY_PREFS}, which an update over such a build still reads where nothing is
 * kept under PREFS yet (the choice the person made before the update, not the system's for its first start).
 */
final class ThemePrefs {
    private ThemePrefs() {}

    static final String PREFS = "invar", LEGACY_PREFS = "mbui", KEY = "theme_pref";

    /**
     * The theme to start in: {@code now}, what PREFS keeps (null: nothing kept there), else {@code before}, what
     * LEGACY_PREFS keeps (null: nothing); "light" or "dark" as kept, anything else "system".
     */
    static String pick(String now, String before) {
        String v = now != null ? now : before;
        return "light".equals(v) || "dark".equals(v) ? v : "system";
    }

    /**
     * Effective host dark-mode state for system bars and safe-area ground:
     * {@code explicitDark >= 0} reflects an explicit {@code hostapi::set_dark} override (0 light, 1 dark);
     * {@code explicitDark < 0} follows saved theme preference ("dark"/"light") or live {@code systemNight} ("system").
     */
    static boolean effectiveDark(int explicitDark, String pref, boolean systemNight) {
        if (explicitDark >= 0) return explicitDark != 0;
        if ("dark".equals(pref)) return true;
        if ("light".equals(pref)) return false;
        return systemNight;
    }

    /**
     * Actions one Activity must take in {@code onConfigurationChanged} for a night-mode update:
     * bit 0 (1) = apply dark state to this Activity's own bars &amp; safe-area ground ({@code explicitDark < 0});
     * bit 1 (2) = update process-wide {@code Host.systemDark} and request a frame ({@code systemNight != prevSystemDark}).
     * Decoupling bit 0 from {@code prevSystemDark} ensures a second live Activity (e.g. MainActivity + OverActivity)
     * still syncs its own window even after the first Activity already flipped {@code Host.systemDark}.
     */
    static int configChangeActions(int explicitDark, boolean prevSystemDark, boolean systemNight) {
        int actions = 0;
        if (explicitDark < 0) actions |= 1;
        if (systemNight != prevSystemDark) actions |= 2;
        return actions;
    }
}
