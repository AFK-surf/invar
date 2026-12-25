package dev.invar;

/**
 * Why a browser's page is not there, the kind of failure that is and the address it is about ({@code error},
 * {@code error_kind} and {@code error_url} of its state): one value, so that the app's thread never reads the words of one
 * failure with the kind or the address of another.
 */
final class PageError {
    static final PageError NONE = new PageError("", "none", "");

    final String why;
    final String kind;
    final String url;

    private PageError(String why, String kind, String url) {
        this.why = why;
        this.kind = kind;
        this.url = url == null ? "" : url;
    }

    /** A page that did not load (offline, a certificate, an address or a partition refused). */
    static PageError loadFailed(String why, String url) {
        return new PageError(why == null || why.isEmpty() ? "the page could not be loaded" : why, "load_failed",
                url);
    }

    /** The page's process ended (a crash, its memory taken by the system). */
    static PageError rendererExited(String url) {
        return new PageError("the page's process ended", "renderer_exited", url);
    }

    /** The same failure, said of another address asked for. */
    PageError at(String url) {
        return new PageError(why, kind, url);
    }
}
