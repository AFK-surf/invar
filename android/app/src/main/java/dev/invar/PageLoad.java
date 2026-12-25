package dev.invar;

/**
 * Which document a browser's WebView shows and why its last load did not come ({@code path} and {@code error} of its
 * state), from what its WebViewClient is told (main thread; read on any). Pure JDK: android/url/PageLoadTest.java has the
 * orders a WebView tells them in.
 *
 * <p>{@code getUrl()} is no such address: it is the one asked for from the moment a load is. And a WebView tells a start
 * right before a failure it has told none for, so a start of a document already on screen may be of its own end.
 */
final class PageLoad {
    /** The address of the document on screen: "" before the first. */
    volatile String url = "";
    volatile PageError error = PageError.NONE;

    /** The WebView's own error page is there or about to be: it keeps the address before it. */
    private boolean errorPage;
    /** The address the document on screen loaded from, while more of it may come ("" none). */
    private String half = "";
    /** The start told with no commit since ("" none), and what stood before it. */
    private String begun = "", begunWas = "";
    private PageError errorWas = PageError.NONE;
    private boolean errorPageWas;

    /** onPageStarted. */
    void started(String u) {
        begunWas = begun;
        errorWas = error;
        errorPageWas = errorPage;
        begun = u == null ? "" : u;
        error = PageError.NONE;
        errorPage = false;
    }

    /** doUpdateVisitedHistory: a document committed, or the one there gave itself this address. */
    void committed(String u) {
        // (about:blank: what a WebView starts on)
        if (u == null || u.isEmpty() || (url.isEmpty() && "about:blank".equals(u))) return;
        boolean loaded = !begun.isEmpty();
        begun = "";
        // (a refused certificate's page has its failure told, and may have no onReceivedError)
        if (errorPage || (loaded && u.equals(error.url))) return;
        url = u;
        if (loaded) half = u;
    }

    /** onPageFinished. */
    void finished(String u) {
        if (half.equals(u)) half = "";
    }

    /**
     * onReceivedError for the main frame: the failure to tell, or null where there is none. A document left or stopped as
     * it has only just committed is told as failed with no cause (net::ERR_FAILED), even after the failure of the
     * page it was left for: what stood before stands. One cut short by its server has a cause, and stays on screen.
     */
    PageError failed(String why, String u) {
        boolean its = !half.isEmpty() && half.equals(u);
        if (its && "net::ERR_FAILED".equals(why)) {
            half = "";
            if (begun.equals(u)) {
                begun = begunWas;
                error = errorWas;
                errorPage = errorPageWas;
            }
            return null;
        }
        errorPage = !its;
        error = PageError.loadFailed(why, u);
        return error;
    }
}
