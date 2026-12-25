package dev.invar;

/**
 * Why a browser's page is not there, and the kind of failure that is ({@code error} and {@code error_kind} of its
 * state): one value, so that the app's thread never reads the words of one failure with the kind of another.
 */
final class PageError {
    static final PageError NONE = new PageError("", "none");

    final String why;
    final String kind;

    private PageError(String why, String kind) {
        this.why = why;
        this.kind = kind;
    }

    /** A page that did not load (offline, a certificate, an address or a partition refused). */
    static PageError loadFailed(String why) {
        return new PageError(why == null || why.isEmpty() ? "the page could not be loaded" : why, "load_failed");
    }

    /** The page's process ended (a crash, its memory taken by the system). */
    static PageError rendererExited() {
        return new PageError("the page's process ended", "renderer_exited");
    }
}
