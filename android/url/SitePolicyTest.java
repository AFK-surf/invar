package dev.invar;

/**
 * Runs on a JVM without Android; see scripts/check-android-host.sh. SitePolicy: where a site's frames may go and which
 * of its requests are answered, bridged and unbridged, over addresses classed as NativeViews.Site classes them
 * (UrlParts.siteOwnHttpsUrl, UrlParts.siteUnbridgedLocalUrl, its host and scheme).
 */
public final class SitePolicyTest {
    private static final String HOST = "preview.site.invalid";
    private static int failures, checks;

    private static void expect(String name, Object actual, Object expected) {
        checks++;
        if (!java.util.Objects.equals(actual, expected)) {
            System.err.println("FAIL " + name + ": got " + actual + ", expected " + expected);
            failures++;
        }
    }

    // (an address's scheme and host as android.net.Uri has them for these: no Uri on a plain JDK)
    private static String scheme(String u) {
        int c = u.indexOf(':');
        return c <= 0 ? null : u.substring(0, c);
    }

    private static String host(String u) {
        // (an opaque address, blob: or about: or mailto:, has none: its "://" only right after its scheme counts)
        int s = u.indexOf("://");
        if (s < 0 || s != u.indexOf(':')) return null;
        String a = u.substring(s + 3);
        for (int i = 0; i < a.length(); i++) {
            char c = a.charAt(i);
            if (c == '/' || c == '?' || c == '#') {
                a = a.substring(0, i);
                break;
            }
        }
        int at = a.lastIndexOf('@');
        // (its port as Uri.findPortSeparator() finds it: from the end, ASCII digits back to a ':', none where anything
        // else comes first. An IPv6 literal so keeps its brackets, "[::1]" for http://[::1]:8080/ (its ']' stops the
        // search), and one missing its ']' is cut at its last colon as any host: "[:" for http://[::1/x, "[::1" for
        // http://[::1:8080/x)
        int port = -1;
        for (int i = a.length() - 1; i >= 0; i--) {
            char c = a.charAt(i);
            if (c == ':') {
                port = i;
                break;
            }
            if (c < '0' || c > '9') break;
        }
        return port < 0 ? a.substring(at + 1) : a.substring(at + 1, port);
    }

    private static SitePolicy.Nav nav(boolean unbridged, boolean main, String u) {
        boolean has = u != null;
        String sc = has ? scheme(u) : null, h = has ? host(u) : null;
        return SitePolicy.navAction(unbridged, has, main, UrlParts.siteOwnHttpsUrl(u, HOST), UrlParts.siteUnbridgedLocalUrl(u),
                has && HOST.equalsIgnoreCase(h) && ("https".equalsIgnoreCase(sc) || "http".equalsIgnoreCase(sc)),
                has && "about".equalsIgnoreCase(sc));
    }

    private static SitePolicy.Intercept intercept(boolean unbridged, String u) {
        boolean has = u != null;
        return SitePolicy.interceptAction(unbridged, has, UrlParts.siteOwnHttpsUrl(u, HOST),
                has && UrlParts.siteUnbridgedLocalUrl(u), has && HOST.equals(host(u)));
    }

    public static void main(String[] args) {
        final SitePolicy.Nav ALLOW = SitePolicy.Nav.ALLOW, STOP = SitePolicy.Nav.STOP_QUIETLY, LEAVE = SitePolicy.Nav.LEAVE_APP;
        final SitePolicy.Intercept ANSWER = SitePolicy.Intercept.ANSWER, PASS = SitePolicy.Intercept.PASSTHROUGH,
                DENY = SitePolicy.Intercept.DENY_403;

        // ---- the host this test reads an address for (as android.net.Uri.getHost() has it) ----
        expect("host ipv6 port", host("http://[::1]:8080/x"), "[::1]");
        expect("host ipv6", host("https://[2001:db8::1]/p"), "[2001:db8::1]");
        expect("host ipv6 userinfo port", host("http://user@[::1]:1234/q"), "[::1]");
        expect("host ipv4 port", host("https://127.0.0.1:8080/a"), "127.0.0.1");
        expect("host opaque blob ipv6", host("blob:https://[::1]/id"), null);
        expect("host ipv6 no ']'", host("http://[::1/x"), "[:");
        expect("host ipv6 no ']' port", host("http://[::1:8080/x"), "[::1");
        expect("host ipv6 no ']' userinfo", host("http://u@[::1:8080/x"), "[::1");
        expect("host empty port", host("https://" + HOST + ":/x"), HOST);
        expect("host no port digits", host("http://a:b/x"), "a:b");

        // ---- the decision tables themselves, every combination of their inputs ----
        for (int bits = 0; bits < 64; bits++) {
            boolean has = (bits & 1) != 0, main = (bits & 2) != 0, own = (bits & 4) != 0, local = (bits & 8) != 0,
                    httpOwn = (bits & 16) != 0, about = (bits & 32) != 0;
            SitePolicy.Nav want = !has ? STOP : (own || local) ? ALLOW : main ? LEAVE : STOP;
            expect("unbridged nav table " + bits, SitePolicy.navAction(true, has, main, own, local, httpOwn, about), want);
            SitePolicy.Nav wantB = !has ? STOP : (httpOwn || !main || about) ? ALLOW : LEAVE;
            expect("bridged nav table " + bits, SitePolicy.navAction(false, has, main, own, local, httpOwn, about), wantB);
        }
        for (int bits = 0; bits < 16; bits++) {
            boolean has = (bits & 1) != 0, own = (bits & 2) != 0, local = (bits & 4) != 0, ownHost = (bits & 8) != 0;
            SitePolicy.Intercept want = !has ? DENY : own ? ANSWER : local ? PASS : DENY;
            expect("unbridged intercept table " + bits, SitePolicy.interceptAction(true, has, own, local, ownHost), want);
            expect("bridged intercept table " + bits, SitePolicy.interceptAction(false, has, own, local, ownHost),
                    has && ownHost ? ANSWER : PASS);
        }

        // ---- addresses, an unbridged site's: main frame and sub frame ----
        String[] own = {"https://" + HOST + "/", "https://" + HOST + "/a/b?q=1#f", "HTTPS://PREVIEW.SITE.INVALID/x",
                "https://" + HOST + ":443/x"};
        String[] local = {"about:blank", "about:srcdoc", "ABOUT:BLANK", "about:blank#x", "about:srcdoc?x",
                "blob:https://" + HOST + "/0b2c-11"};
        String[] elsewhere = {"http://" + HOST + "/", "https://" + HOST + ":8443/", "https://u@" + HOST + "/",
                "https://" + HOST + ".evil.example/", "https://evil.example/", "http://127.0.0.1:8080/", "http://localhost/",
                "https://[::1]/", "ws://127.0.0.1:9/ws", "wss://evil.example/", "file:///etc/passwd", "javascript:alert(1)",
                "data:text/html,x", "about:settings", "about:", "blob:", "intent://x#Intent;end", "mailto:a@example.com",
                "https://" + HOST + "/\n", "about:blank\t", "blob:https://" + HOST + "/\u0000", "https://" + HOST + "\\@evil.example/",
                // (an IPv6 literal missing its ']', its own host's name bracketed so too: never the site's)
                "http://[::1/x", "http://[::1:8080/x", "https://[" + HOST + "/x", "https://[" + HOST + ":443/x"};
        for (String u : own) {
            expect("unbridged main own " + u, nav(true, true, u), ALLOW);
            expect("unbridged sub own " + u, nav(true, false, u), ALLOW);
            expect("unbridged intercept own " + u, intercept(true, u), ANSWER);
        }
        for (String u : local) {
            expect("unbridged main local " + u, nav(true, true, u), ALLOW);
            expect("unbridged sub local " + u, nav(true, false, u), ALLOW);
            expect("unbridged intercept local " + u, intercept(true, u), PASS);
        }
        for (String u : elsewhere) {
            expect("unbridged main elsewhere " + u, nav(true, true, u), LEAVE);
            expect("unbridged sub elsewhere " + u, nav(true, false, u), STOP);
            expect("unbridged intercept elsewhere " + u, intercept(true, u), DENY);
        }
        expect("unbridged main null", nav(true, true, null), STOP);
        expect("unbridged sub null", nav(true, false, null), STOP);
        expect("unbridged intercept null", intercept(true, null), DENY);

        // ---- a bridged site's, as before SitePolicy (no change) ----
        for (String u : new String[] {"https://" + HOST + "/", "http://" + HOST + "/x", "https://" + HOST + ":8443/",
                "HTTP://PREVIEW.SITE.INVALID/"}) {
            expect("bridged main own host " + u, nav(false, true, u), ALLOW);
            expect("bridged sub own host " + u, nav(false, false, u), ALLOW);
        }
        for (String u : new String[] {"about:blank", "about:srcdoc", "about:settings"}) expect("bridged main about " + u, nav(false, true, u), ALLOW);
        for (String u : new String[] {"https://evil.example/", "http://127.0.0.1:8080/", "ws://127.0.0.1/", "file:///etc/passwd",
                "javascript:alert(1)", "data:text/html,x", "blob:https://" + HOST + "/1", "mailto:a@example.com",
                "http://[::1/x", "http://[::1:8080/x", "https://[" + HOST + "/x"}) {
            expect("bridged main elsewhere " + u, nav(false, true, u), LEAVE);
            expect("bridged sub elsewhere " + u, nav(false, false, u), ALLOW);
        }
        expect("bridged main null", nav(false, true, null), STOP);
        expect("bridged sub null", nav(false, false, null), STOP);
        expect("bridged intercept own", intercept(false, "https://" + HOST + "/x"), ANSWER);
        expect("bridged intercept own http", intercept(false, "http://" + HOST + "/x"), ANSWER);
        expect("bridged intercept elsewhere", intercept(false, "https://evil.example/"), PASS);
        expect("bridged intercept loopback", intercept(false, "http://127.0.0.1:8080/"), PASS);
        expect("bridged intercept blob", intercept(false, "blob:https://" + HOST + "/1"), PASS);
        for (String u : new String[] {"http://[::1/x", "http://[::1:8080/x", "https://[" + HOST + "/x"})
            expect("bridged intercept no ']' " + u, intercept(false, u), PASS);
        expect("bridged intercept null", intercept(false, null), PASS);

        if (failures > 0) {
            System.err.println("SitePolicyTest: " + failures + " of " + checks + " failed");
            System.exit(1);
        }
        System.out.println("SitePolicyTest: ok (" + checks + " checks)");
    }
}
