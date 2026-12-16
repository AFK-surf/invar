package dev.invar;

import java.util.ArrayList;
import java.util.Collection;
import java.util.Collections;
import java.util.HashSet;
import java.util.List;
import java.util.Locale;
import java.util.Set;
import java.util.function.Predicate;

/**
 * Pure-Java HTTP(S) external link routing planner (no Android imports so {@code UrlOpenerTest} runs on any JVM).
 *
 * On Android 12+, implicit web {@code ACTION_VIEW} intents (even with {@code FLAG_ACTIVITY_REQUIRE_NON_BROWSER}) skip
 * installed apps whose {@code autoVerify} domain check has not completed or could not reach the verification service,
 * sending the link straight to the default browser. Given the {@code MATCH_ALL} activities for the target URL and for
 * an unowned {@code .invalid} probe host, {@link #plan} separates domain-specific app packages from generic browsers,
 * skips apps whose user-level "Open supported links" toggle is off, and avoids routing an outgoing link back into the
 * calling package itself.
 */
final class UrlOpener {
    enum Kind {
        /** No external app and no browser matched the URL. */
        NONE,
        /** One or more non-browser apps handle the URL and allow link handling. */
        APP,
        /** Only browsers handle the URL (or matching apps have link handling disabled). */
        BROWSER
    }

    static final class Plan {
        final Kind kind;
        /** Whether {@code FLAG_ACTIVITY_REQUIRE_NON_BROWSER} may run first without matching the calling package. */
        final boolean tryVerifiedFirst;
        /** Candidate app packages in priority order when {@link #kind} is {@link Kind#APP}. */
        final List<String> appPackages;
        /** Explicit browser packages when avoiding self-reopen; empty when standard implicit browser dispatch is safe. */
        final List<String> browserPackages;

        Plan(Kind kind, boolean tryVerifiedFirst, List<String> appPackages, List<String> browserPackages) {
            this.kind = kind;
            this.tryVerifiedFirst = tryVerifiedFirst;
            this.appPackages = Collections.unmodifiableList(appPackages);
            this.browserPackages = Collections.unmodifiableList(browserPackages);
        }
    }

    private UrlOpener() {}

    /** Normalized {@code "http"} or {@code "https"} scheme, or {@code null} for non-web schemes. */
    static String webScheme(String scheme) {
        if (scheme == null) return null;
        String lower = scheme.toLowerCase(Locale.ROOT);
        return "https".equals(lower) || "http".equals(lower) ? lower : null;
    }

    /**
     * Picks a browser package that both handles the HTTP(S) URL and implements
     * {@code android.support.customtabs.action.CustomTabsService}, preferring the default browser when eligible.
     * Never returns {@code selfPackage} or the {@code "android"} resolver package. Returns {@code null} if no
     * Custom Tabs browser is available so callers fall back to external {@code ACTION_VIEW}.
     */
    static String pickCustomTabsPackage(
            String selfPackage,
            List<String> matchedPackages,
            Collection<String> customTabsServicePackages,
            String defaultBrowserPackage) {
        if (matchedPackages == null || customTabsServicePackages == null || customTabsServicePackages.isEmpty()) {
            return null;
        }
        Set<String> supported = new HashSet<>();
        for (String pkg : customTabsServicePackages) {
            if (pkg != null && !pkg.isEmpty() && !"android".equals(pkg) && !pkg.equals(selfPackage)) {
                supported.add(pkg);
            }
        }
        if (supported.isEmpty()) return null;
        if (defaultBrowserPackage != null
                && !defaultBrowserPackage.isEmpty()
                && supported.contains(defaultBrowserPackage)
                && matchedPackages.contains(defaultBrowserPackage)) {
            return defaultBrowserPackage;
        }
        for (String pkg : matchedPackages) {
            if (pkg != null && supported.contains(pkg)) {
                return pkg;
            }
        }
        return null;
    }

    static Plan plan(
            String selfPackage,
            List<String> matchedPackages,
            Collection<String> browserPackages,
            String defaultBrowserPackage,
            Predicate<String> linkHandlingAllowed) {
        Set<String> browsers = new HashSet<>();
        List<String> orderedBrowsers = new ArrayList<>();
        if (browserPackages != null) {
            for (String b : browserPackages) {
                if (b != null && !b.isEmpty() && !"android".equals(b) && !b.equals(selfPackage) && browsers.add(b)) {
                    orderedBrowsers.add(b);
                }
            }
        }

        boolean selfMatched = false;
        List<String> matchedBrowsers = new ArrayList<>();
        Set<String> seenApps = new HashSet<>();
        List<String> appPackages = new ArrayList<>();

        if (matchedPackages != null) {
            for (String pkg : matchedPackages) {
                if (pkg == null || pkg.isEmpty() || "android".equals(pkg)) continue;
                if (pkg.equals(selfPackage)) {
                    selfMatched = true;
                    continue;
                }
                if (browsers.contains(pkg)) {
                    if (!matchedBrowsers.contains(pkg)) matchedBrowsers.add(pkg);
                    continue;
                }
                if (seenApps.add(pkg) && (linkHandlingAllowed == null || linkHandlingAllowed.test(pkg))) {
                    appPackages.add(pkg);
                }
            }
        }

        List<String> explicitBrowsers = Collections.emptyList();
        if (selfMatched && !browsers.isEmpty()) {
            if (defaultBrowserPackage != null
                    && !defaultBrowserPackage.isEmpty()
                    && !"android".equals(defaultBrowserPackage)
                    && !defaultBrowserPackage.equals(selfPackage)
                    && browsers.contains(defaultBrowserPackage)) {
                explicitBrowsers = Collections.singletonList(defaultBrowserPackage);
            } else {
                explicitBrowsers = !matchedBrowsers.isEmpty() ? matchedBrowsers : orderedBrowsers;
            }
        }

        if (!appPackages.isEmpty()) {
            return new Plan(Kind.APP, !selfMatched, appPackages, explicitBrowsers);
        }

        if (matchedBrowsers.isEmpty() && browsers.isEmpty()) {
            return new Plan(Kind.NONE, false, Collections.emptyList(), Collections.emptyList());
        }

        return new Plan(Kind.BROWSER, false, Collections.emptyList(), explicitBrowsers);
    }
}
