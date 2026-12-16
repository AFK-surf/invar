package dev.invar;

import java.util.Arrays;
import java.util.Collections;
import java.util.HashSet;
import java.util.Set;

/** Runs on a JVM without Android; see scripts/check-android-host.sh. */
public final class UrlOpenerTest {
    private static int failures;

    private static void expect(String name, Object actual, Object expected) {
        if (!java.util.Objects.equals(actual, expected)) {
            System.err.println("FAIL " + name + ": got " + actual + ", expected " + expected);
            failures++;
        }
    }

    public static void main(String[] args) {
        expect("https scheme normalized", UrlOpener.webScheme("HTTPS"), "https");
        expect("http scheme normalized", UrlOpener.webScheme("Http"), "http");
        expect("custom scheme rejected", UrlOpener.webScheme("slack"), null);
        expect("null scheme rejected", UrlOpener.webScheme(null), null);

        // Installed GitHub app + Chrome: selects GitHub even when App Links verification is incomplete.
        UrlOpener.Plan gh = UrlOpener.plan(
                "dev.invar.demo",
                Arrays.asList("com.github.android", "com.android.chrome"),
                Collections.singletonList("com.android.chrome"),
                "com.android.chrome",
                pkg -> true);
        expect("github app kind", gh.kind, UrlOpener.Kind.APP);
        expect("github app tries verified first", gh.tryVerifiedFirst, true);
        expect("github app target list", gh.appPackages, Collections.singletonList("com.github.android"));
        expect("github app implicit browser fallback", gh.browserPackages, Collections.emptyList());

        // Duplicate activities within the same package deduplicate to one package target.
        UrlOpener.Plan dedup = UrlOpener.plan(
                "dev.invar.demo",
                Arrays.asList("com.github.android", "com.github.android", "com.android.chrome"),
                Collections.singletonList("com.android.chrome"),
                "com.android.chrome",
                pkg -> true);
        expect("dedup package list", dedup.appPackages, Collections.singletonList("com.github.android"));

        // Multiple non-browser apps preserve priority order for chooser fallback.
        UrlOpener.Plan multi = UrlOpener.plan(
                "dev.invar.demo",
                Arrays.asList("com.github.android", "com.example.gitclient", "com.android.chrome"),
                Collections.singletonList("com.android.chrome"),
                "com.android.chrome",
                pkg -> true);
        expect("multi app kind", multi.kind, UrlOpener.Kind.APP);
        expect("multi app order", multi.appPackages, Arrays.asList("com.github.android", "com.example.gitclient"));

        // User explicitly disabled "Open supported links" for GitHub -> falls back to browser.
        Set<String> disabled = new HashSet<>(Collections.singletonList("com.github.android"));
        UrlOpener.Plan optOut = UrlOpener.plan(
                "dev.invar.demo",
                Arrays.asList("com.github.android", "com.android.chrome"),
                Collections.singletonList("com.android.chrome"),
                "com.android.chrome",
                pkg -> !disabled.contains(pkg));
        expect("opt-out falls back to browser", optOut.kind, UrlOpener.Kind.BROWSER);
        expect("opt-out uses system default browser dispatch", optOut.browserPackages, Collections.emptyList());

        // Plain web link with only browsers installed -> implicit browser dispatch.
        UrlOpener.Plan webOnly = UrlOpener.plan(
                "dev.invar.demo",
                Arrays.asList("com.android.chrome", "org.mozilla.firefox"),
                Arrays.asList("com.android.chrome", "org.mozilla.firefox"),
                "com.android.chrome",
                pkg -> true);
        expect("web-only kind", webOnly.kind, UrlOpener.Kind.BROWSER);
        expect("web-only leaves package unset", webOnly.browserPackages, Collections.emptyList());

        // Outgoing link matching calling package's own host -> never loops back into self; targets default browser.
        UrlOpener.Plan selfDefault = UrlOpener.plan(
                "dev.invar.demo",
                Arrays.asList("dev.invar.demo", "com.android.chrome", "org.mozilla.firefox"),
                Arrays.asList("com.android.chrome", "org.mozilla.firefox"),
                "org.mozilla.firefox",
                pkg -> true);
        expect("self-matched kind", selfDefault.kind, UrlOpener.Kind.BROWSER);
        expect("self-matched targets default browser", selfDefault.browserPackages,
                Collections.singletonList("org.mozilla.firefox"));

        // Self-matched when no single default browser is set ("android" resolver) -> targets matched browsers in order.
        UrlOpener.Plan selfNoDefault = UrlOpener.plan(
                "dev.invar.demo",
                Arrays.asList("dev.invar.demo", "com.android.chrome", "org.mozilla.firefox"),
                Arrays.asList("com.android.chrome", "org.mozilla.firefox"),
                "android",
                pkg -> true);
        expect("self-matched resolver kind", selfNoDefault.kind, UrlOpener.Kind.BROWSER);
        expect("self-matched resolver targets browsers", selfNoDefault.browserPackages,
                Arrays.asList("com.android.chrome", "org.mozilla.firefox"));

        // Self-matched alongside another non-browser app -> skips REQUIRE_NON_BROWSER (which could pick self), targets other app, keeps safe browser fallback.
        UrlOpener.Plan selfPlusOther = UrlOpener.plan(
                "dev.invar.demo",
                Arrays.asList("dev.invar.demo", "com.example.companion", "com.android.chrome"),
                Collections.singletonList("com.android.chrome"),
                "com.android.chrome",
                pkg -> true);
        expect("self plus other kind", selfPlusOther.kind, UrlOpener.Kind.APP);
        expect("self plus other skips implicit non-browser flag", selfPlusOther.tryVerifiedFirst, false);
        expect("self plus other targets companion", selfPlusOther.appPackages,
                Collections.singletonList("com.example.companion"));
        expect("self plus other keeps explicit browser fallback", selfPlusOther.browserPackages,
                Collections.singletonList("com.android.chrome"));

        // Headless device with no browser and no external handler -> NONE.
        UrlOpener.Plan none = UrlOpener.plan(
                "dev.invar.demo",
                Collections.singletonList("dev.invar.demo"),
                Collections.emptyList(),
                null,
                pkg -> true);
        expect("no browser and only self returns NONE", none.kind, UrlOpener.Kind.NONE);

        // Custom Tabs package picker: prefers default browser when it implements CustomTabsService.
        expect("pickCustomTabsPackage prefers default browser",
                UrlOpener.pickCustomTabsPackage(
                        "dev.invar.demo",
                        Arrays.asList("com.github.android", "org.mozilla.firefox", "com.android.chrome"),
                        Arrays.asList("com.android.chrome", "org.mozilla.firefox"),
                        "com.android.chrome"),
                "com.android.chrome");

        // Default browser lacks CustomTabsService -> picks another matched browser that supports it.
        expect("pickCustomTabsPackage falls back to other CT browser",
                UrlOpener.pickCustomTabsPackage(
                        "dev.invar.demo",
                        Arrays.asList("com.github.android", "com.plain.browser", "org.mozilla.firefox"),
                        Collections.singletonList("org.mozilla.firefox"),
                        "com.plain.browser"),
                "org.mozilla.firefox");

        // Only App Links or plain browsers without CustomTabsService -> returns null (external ACTION_VIEW fallback).
        expect("pickCustomTabsPackage rejects non-CT handlers",
                UrlOpener.pickCustomTabsPackage(
                        "dev.invar.demo",
                        Arrays.asList("com.github.android", "com.plain.browser"),
                        Collections.emptyList(),
                        "com.plain.browser"),
                null);

        // Never selects self package or Android resolver pseudo-package.
        expect("pickCustomTabsPackage skips self and android",
                UrlOpener.pickCustomTabsPackage(
                        "dev.invar.demo",
                        Arrays.asList("dev.invar.demo", "android"),
                        Arrays.asList("dev.invar.demo", "android"),
                        "dev.invar.demo"),
                null);

        if (failures != 0) throw new AssertionError(failures + " UrlOpener test(s) failed");
        System.out.println("UrlOpener tests passed");
    }
}
