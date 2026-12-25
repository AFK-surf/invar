package dev.invar;

/** Pure-JDK unit tests for {@link PageError}: each failure's words with its own kind, in the hosts' wire names. */
public final class PageErrorTest {
    private static void check(PageError e, String why, String kind) {
        if (!e.why.equals(why) || !e.kind.equals(kind))
            throw new AssertionError("PageErrorTest failed: \"" + e.why + "\" is " + e.kind + ", wanted \"" + why + "\" " + kind);
    }

    public static void main(String[] args) {
        check(PageError.NONE, "", "none");
        check(PageError.loadFailed("net::ERR_CONNECTION_REFUSED"), "net::ERR_CONNECTION_REFUSED", "load_failed");
        check(PageError.loadFailed(""), "the page could not be loaded", "load_failed");
        check(PageError.loadFailed(null), "the page could not be loaded", "load_failed");
        check(PageError.rendererExited(), "the page's process ended", "renderer_exited");
        System.out.println("PageErrorTest passed");
    }
}
