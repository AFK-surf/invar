package dev.invar;

/**
 * Where a site's (NativeView::site) frames may go and which of its requests are answered, as NativeViews' Site has
 * its WebViewClient decide them: one place for both, bridged and unbridged (bridged=false, an untrusted offline
 * preview). The caller says what the address is (its own host's, about:blank / about:srcdoc / blob:, ...); this says
 * what is done. No android.* here, so android/url/SitePolicyTest.java runs every case on a plain JDK.
 */
final class SitePolicy {
    private SitePolicy() {}

    /** What shouldOverrideUrlLoading does with a navigation. */
    enum Nav {
        /** let the WebView go there (false) */
        ALLOW,
        /** stopped, nothing said (true) */
        STOP_QUIETLY,
        /** stopped, said to the app as a link left by (leave) (true) */
        LEAVE_APP
    }

    /** What shouldInterceptRequest does with a request. */
    enum Intercept {
        /** answered by the app (the site's own) */
        ANSWER,
        /** left to the WebView (null) */
        PASSTHROUGH,
        /** refused, an empty 403 */
        DENY_403
    }

    /**
     * A navigation of a site's frame. `hasUrl`: the request has an address. `isOwnSite`: its own host's https address
     * and nothing else (NativeViews.Site.isOwnSiteUrl). `isLocal`: about:blank, about:srcdoc or blob:
     * (UrlParts.siteUnbridgedLocalUrl). `isHttpOwnHost`: http or https on its own host, any port (a bridged site's own).
     * `isAbout`: an about: address.
     *
     * An unbridged site: any frame only its own host's https addresses, about:blank, about:srcdoc and blob:; a frame's
     * elsewhere stopped quietly, its main frame's said to the app. A bridged one: its own host's (http or https) and any
     * frame's let go; its main frame's about: too; its main frame's elsewhere said. No address: stopped.
     */
    static Nav navAction(boolean unbridged, boolean hasUrl, boolean isMainFrame, boolean isOwnSite, boolean isLocal,
            boolean isHttpOwnHost, boolean isAbout) {
        if (!hasUrl) return Nav.STOP_QUIETLY;
        if (unbridged) {
            if (isOwnSite || isLocal) return Nav.ALLOW;
            return isMainFrame ? Nav.LEAVE_APP : Nav.STOP_QUIETLY;
        }
        if (isHttpOwnHost) return Nav.ALLOW;
        if (!isMainFrame) return Nav.ALLOW;
        if (isAbout) return Nav.ALLOW;
        return Nav.LEAVE_APP;
    }

    /**
     * A request of a site's page or frames. `isOwnSite`, `isLocal` as navAction's; `isOwnHost`: its host is its own
     * (any scheme, a bridged site's answered ones).
     *
     * An unbridged site: no request of it leaves the device (a frame's first load included, which navAction is not asked
     * of): its own host's https answered, about: and blob: its page's own, any other (and one with no address)
     * refused. A bridged one: its own host's answered, any other the WebView's.
     */
    static Intercept interceptAction(boolean unbridged, boolean hasUrl, boolean isOwnSite, boolean isLocal,
            boolean isOwnHost) {
        if (unbridged) {
            if (!hasUrl) return Intercept.DENY_403;
            if (isOwnSite) return Intercept.ANSWER;
            if (isLocal) return Intercept.PASSTHROUGH;
            return Intercept.DENY_403;
        }
        return hasUrl && isOwnHost ? Intercept.ANSWER : Intercept.PASSTHROUGH;
    }
}
