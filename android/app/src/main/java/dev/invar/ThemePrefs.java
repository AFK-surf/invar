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
}
