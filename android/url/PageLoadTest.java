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

    private static void begins(PageLoad p, String u, boolean want) {
        if (p.started(u) != want) throw new AssertionError("PageLoadTest failed: a load begins: " + !want);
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

        // cut off by its server at once: its failure and finish first, then what came of it, with no finish: on screen,
        // its failure standing, and no load going on
        p = on(A);
        p.finished(A);
        begins(p, SLOW, true);
        told(p.failed("net::ERR_CONTENT_LENGTH_MISMATCH", SLOW), true);
        p.finished(SLOW);
        begins(p, SLOW, false);
        is(p, A, "net::ERR_CONTENT_LENGTH_MISMATCH", SLOW);
        p.committed(SLOW);
        is(p, SLOW, "net::ERR_CONTENT_LENGTH_MISMATCH", SLOW);
        p.committed(SLOW + "#e");
        is(p, SLOW + "#e", "net::ERR_CONTENT_LENGTH_MISMATCH", SLOW);
        // that one loaded again: a load as any, and cut off as any
        begins(p, SLOW, true);
        is(p, SLOW + "#e", "", "");
        told(p.failed("net::ERR_CONTENT_LENGTH_MISMATCH", SLOW), true);
        p.finished(SLOW);
        begins(p, SLOW, false);
        p.committed(SLOW);
        is(p, SLOW, "net::ERR_CONTENT_LENGTH_MISMATCH", SLOW);
        // the page it was asked for from still loading, its own end told in the midst of that: before what came of the one
        // cut off, or once that has begun
        for (int begun = 0; begun < 2; begun++) {
            p = on(A);
            begins(p, SLOW, true);
            told(p.failed("net::ERR_CONTENT_LENGTH_MISMATCH", SLOW), true);
            p.finished(SLOW);
            if (begun == 1) begins(p, SLOW, false);
            begins(p, A, true);
            told(p.failed(CUT, A), false);
            p.finished(A);
            is(p, A, "net::ERR_CONTENT_LENGTH_MISMATCH", SLOW);
            if (begun == 0) begins(p, SLOW, false);
            p.committed(SLOW);
            is(p, SLOW, "net::ERR_CONTENT_LENGTH_MISMATCH", SLOW);
        }
        // all there after all: no failure left
        p.finished(SLOW);
        is(p, SLOW, "", "");
        // on from it to a page left as it has just committed: none of the one cut off in that
        begins(p, A, true);
        p.committed(A);
        p.started(A);
        told(p.failed(CUT, A), false);
        is(p, A, "", "");
        // the app asks for the one that failed again before anything came of it: a load
        p = on(A);
        p.finished(A);
        p.started(DOWN);
        p.failed(REFUSED, DOWN);
        p.finished(DOWN);
        p.error = PageError.NONE;
        begins(p, DOWN, true);
        p.committed(DOWN);
        is(p, DOWN, "", "");
        // and once its error page is there: a load, whoever asks
        p = on(A);
        p.finished(A);
        p.started(DOWN);
        p.failed(REFUSED, DOWN);
        p.finished(DOWN);
        p.committed(DOWN);
        begins(p, DOWN, true);
        is(p, A, "", "");
        // another page in between: no part of it
        p = on(A);
        p.finished(A);
        p.started(DOWN);
        p.failed(REFUSED, DOWN);
        begins(p, SLOW, true);
        is(p, A, "", "");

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
