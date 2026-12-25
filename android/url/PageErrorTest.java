package dev.invar;

/** Pure-JDK unit tests for {@link PageError}: each failure's words with its own kind and address, in the hosts' wire names. */
public final class PageErrorTest {
    private static final String AT = "https://example.com/a";

    private static void check(PageError e, String why, String kind, String url) {
        if (!e.why.equals(why) || !e.kind.equals(kind) || !e.url.equals(url))
            throw new AssertionError("PageErrorTest failed: \"" + e.why + "\" is " + e.kind + " at \"" + e.url
                    + "\", wanted \"" + why + "\" " + kind + " at \"" + url + "\"");
    }

    public static void main(String[] args) {
        check(PageError.NONE, "", "none", "");
        check(PageError.loadFailed("net::ERR_CONNECTION_REFUSED", AT), "net::ERR_CONNECTION_REFUSED", "load_failed", AT);
        check(PageError.loadFailed("", AT), "the page could not be loaded", "load_failed", AT);
        check(PageError.loadFailed(null, null), "the page could not be loaded", "load_failed", "");
        check(PageError.rendererExited(AT), "the page's process ended", "renderer_exited", AT);
        check(PageError.rendererExited(AT).at("https://example.com/b"), "the page's process ended", "renderer_exited",
                "https://example.com/b");
        System.out.println("PageErrorTest passed");
    }
}
