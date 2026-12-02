package dev.invar;

/**
 * The theme a start draws in (ThemePrefs.pick, Host.cachedThemePref): what this host keeps first; where it keeps nothing
 * yet (an update over a build that kept it under the legacy name), what that one kept; anything else "system".
 */
public final class ThemePrefsTest {
    private static int failed;

    private static void check(String got, String want, String what) {
        if (want.equals(got)) return;
        failed++;
        StackTraceElement at = new Throwable().getStackTrace()[1];
        System.err.println("ThemePrefsTest.java:" + at.getLineNumber() + ": failed: " + what + ": got " + got + ", want " + want);
    }

    public static void main(String[] args) {
        if (!"invar".equals(ThemePrefs.PREFS) || !"mbui".equals(ThemePrefs.LEGACY_PREFS) || !"theme_pref".equals(ThemePrefs.KEY)) {
            System.err.println("ThemePrefsTest: the preferences' names moved: an update would lose the person's choice");
            System.exit(1);
        }
        // nothing kept under the new name: the legacy one's choice (an update over an older build)
        check(ThemePrefs.pick(null, "dark"), "dark", "legacy dark kept across the update");
        check(ThemePrefs.pick(null, "light"), "light", "legacy light kept across the update");
        check(ThemePrefs.pick(null, "system"), "system", "legacy system");
        check(ThemePrefs.pick(null, null), "system", "nothing kept anywhere: the system's");
        check(ThemePrefs.pick(null, "sepia"), "system", "legacy junk: the system's");
        // kept under the new name: that, whatever the legacy one says
        check(ThemePrefs.pick("light", "dark"), "light", "new light over legacy dark");
        check(ThemePrefs.pick("dark", "light"), "dark", "new dark over legacy light");
        check(ThemePrefs.pick("system", "dark"), "system", "new system (chosen since the update) over legacy dark");
        check(ThemePrefs.pick("dark", null), "dark", "new dark, no legacy");
        check(ThemePrefs.pick("", "dark"), "system", "new junk is still a choice kept: not the legacy one");
        if (failed > 0) {
            System.err.println("ThemePrefsTest: " + failed + " failed");
            System.exit(1);
        }
        System.out.println("ThemePrefsTest: ok");
    }
}
