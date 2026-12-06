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
        // runtime system dark-mode sync follows live night mode until explicit hostapi::set_dark override
        check(String.valueOf(ThemePrefs.effectiveDark(-1, "system", true)), "true", "unset follows system dark");
        check(String.valueOf(ThemePrefs.effectiveDark(-1, "system", false)), "false", "unset follows system light");
        check(String.valueOf(ThemePrefs.effectiveDark(-1, "dark", false)), "true", "saved dark pref wins over light");
        check(String.valueOf(ThemePrefs.effectiveDark(-1, "light", true)), "false", "saved light pref wins over dark");
        check(String.valueOf(ThemePrefs.effectiveDark(0, "dark", true)), "false", "explicit light beats dark pref/system");
        check(String.valueOf(ThemePrefs.effectiveDark(0, "system", true)), "false", "explicit light locks against system dark");
        check(String.valueOf(ThemePrefs.effectiveDark(1, "light", false)), "true", "explicit dark beats light pref/system");
        check(String.valueOf(ThemePrefs.effectiveDark(1, "system", false)), "true", "explicit dark locks against system light");
        // dual-Activity config change: both notification orders (Main->Over and Over->Main) must sync both windows
        for (int order = 0; order < 2; order++) {
            boolean systemDark = false;
            boolean mainDark = false;
            boolean overDark = false;
            int frames = 0;
            for (int step = 0; step < 2; step++) {
                boolean isMain = (order == 0) ? (step == 0) : (step == 1);
                int actions = ThemePrefs.configChangeActions(-1, systemDark, true);
                if ((actions & 1) != 0) {
                    boolean eff = ThemePrefs.effectiveDark(-1, "system", true);
                    if (isMain) mainDark = eff; else overDark = eff;
                }
                if ((actions & 2) != 0) {
                    systemDark = true;
                    frames++;
                }
            }
            check(String.valueOf(mainDark), "true", "dual-activity order " + order + " updates main");
            check(String.valueOf(overDark), "true", "dual-activity order " + order + " updates over");
            check(String.valueOf(frames), "1", "dual-activity order " + order + " requests frame once");
        }
        // explicit override in OverActivity: configChange does not clear explicitDark, and MainActivity.onResume re-applies it
        check(String.valueOf(ThemePrefs.configChangeActions(1, false, true)), "2", "explicit dark skips apply on config change but still notifies frame");
        check(String.valueOf(ThemePrefs.effectiveDark(1, "system", false)), "true", "MainActivity onResume re-applies OverActivity explicit dark");
        if (failed > 0) {
            System.err.println("ThemePrefsTest: " + failed + " failed");
            System.exit(1);
        }
        System.out.println("ThemePrefsTest: ok");
    }
}
