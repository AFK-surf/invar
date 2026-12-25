package dev.invar;

/** Pure-JDK unit tests for {@link PageLoad}, by the orders WebView 133 tells its client (recorded on an emulator). */
public final class PageLoadTest {
    private static final String A = "http://localhost:8765/a", SLOW = "http://localhost:8765/slow",
            DOWN = "http://localhost:8766/one", REFUSED = "net::ERR_CONNECTION_REFUSED", CUT = "net::ERR_FAILED";

    private static void is(PageLoad p, String url, String why, String at) {
        if (!p.url.equals(url) || !p.error.why.equals(why) || !p.error.url.equals(at))
            throw new AssertionError("PageLoadTest failed: at \"" + p.url + "\", \"" + p.error.why + "\" of \"" + p.error.url
                    + "\"; wanted \"" + url + "\", \"" + why + "\" of \"" + at + "\"");
    }

    private static void told(PageError e, boolean want) {
        if ((e != null) != want) throw new AssertionError("PageLoadTest failed: failure told " + (e != null));
    }

    private static PageLoad on(String u) {
        PageLoad p = new PageLoad();
        p.committed("about:blank");
        is(p, "", "", "");
        p.started(u);
        p.committed(u);
        is(p, u, "", "");
        return p;
    }

    public static void main(String[] args) {
        // a page that fails: the one before it keeps its address, through the error page's commit
        PageLoad p = on(A);
        p.finished(A);
        p.started(DOWN);
        told(p.failed(REFUSED, DOWN), true);
        p.finished(DOWN);
        p.committed(DOWN);
        is(p, A, REFUSED, DOWN);
        // the app asks for another (its failure let go of) before the error page has come: not taken for a page
        p.started(DOWN);
        p.failed(REFUSED, DOWN);
        p.error = PageError.NONE;
        p.committed(DOWN);
        is(p, A, "", "");
        // on to a page: no failure; its own addresses after
        p.started(SLOW);
        is(p, A, "", "");
        p.committed(SLOW);
        p.committed(SLOW + "#b");
        is(p, SLOW + "#b", "", "");

        // stopped as it has just committed, an address of its own already given: no failure
        p = on(SLOW);
        p.committed(SLOW + "#a");
        p.started(SLOW);
        told(p.failed(CUT, SLOW), false);
        p.finished(SLOW);
        is(p, SLOW + "#a", "", "");
        p.committed(SLOW + "#c");
        is(p, SLOW + "#c", "", "");

        // left as it has just committed, its end told after the failure of the page it was left for
        p = on(SLOW);
        p.started(DOWN);
        told(p.failed(REFUSED, DOWN), true);
        p.finished(DOWN);
        p.started(SLOW);
        told(p.failed(CUT, SLOW), false);
        p.finished(SLOW);
        is(p, SLOW, REFUSED, DOWN);
        p.error = PageError.NONE;
        p.committed(DOWN);
        is(p, SLOW, "", "");

        // cut short by its server: told, the page and its own addresses still there, back to its first too
        p = on(SLOW);
        p.started(SLOW);
        told(p.failed("net::ERR_CONTENT_LENGTH_MISMATCH", SLOW), true);
        p.finished(SLOW);
        is(p, SLOW, "net::ERR_CONTENT_LENGTH_MISMATCH", SLOW);
        p.committed(SLOW + "#d");
        is(p, SLOW + "#d", "net::ERR_CONTENT_LENGTH_MISMATCH", SLOW);
        p.committed(SLOW);
        is(p, SLOW, "net::ERR_CONTENT_LENGTH_MISMATCH", SLOW);

        // the same word of a page that never came, or of one all there loaded again: a failure as any
        p = on(A);
        p.finished(A);
        p.started(DOWN);
        told(p.failed(CUT, DOWN), true);
        p.committed(DOWN);
        is(p, A, CUT, DOWN);
        p = on(A);
        p.finished(A);
        p.started(A);
        told(p.failed(CUT, A), true);
        is(p, A, CUT, A);

        // a refused certificate: its failure set apart, its page's commit not taken
        p = on(A);
        p.finished(A);
        p.started(DOWN);
        p.error = PageError.loadFailed("the site's certificate was refused", DOWN);
        p.committed(DOWN);
        is(p, A, "the site's certificate was refused", DOWN);
        System.out.println("PageLoadTest passed");
    }
}
