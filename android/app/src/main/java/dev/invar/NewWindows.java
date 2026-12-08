package dev.invar;

import android.os.Handler;
import android.os.Message;
import android.webkit.WebResourceRequest;
import android.webkit.WebResourceResponse;
import android.webkit.WebSettings;
import android.webkit.WebView;
import android.webkit.WebViewClient;

/**
 * The new windows a browser's page asks for (`target="_blank"`, `window.open`) where the app asked to be told of them
 * (NativeView::browser's `open_tab`): each handed a WebView of its own that is never shown, runs no script, reads no
 * file and loads nothing (its network loads blocked, any request it would make answered empty here), only to learn the
 * address the window was to go to: told (`Told`) once, and the WebView destroyed at once after, or after TIMEOUT_MS
 * where it learns none (a window opened with no address). At most MAX at a time; all destroyed as the browser closes.
 * Main thread.
 */
final class NewWindows {
    /** A new window's address and whether a person's gesture set it off. */
    interface Told {
        void told(String url, boolean gesture);
    }

    /** A window's WebView, just made, put where its browser's is (its profile): whether it was. */
    interface Prepare {
        boolean prepare(WebView w);
    }

    static final int MAX = 4;
    static final long TIMEOUT_MS = 2000;

    final Handler main;
    /** The windows' WebViews not yet destroyed, each with what destroys it. */
    final java.util.LinkedHashMap<WebView, Runnable> live = new java.util.LinkedHashMap<>();
    boolean closed;

    NewWindows(Handler main) {
        this.main = main;
    }

    /**
     * The new window `msg` (WebChromeClient.onCreateWindow's) handed a WebView that only learns its address: true, or
     * false where none is taken (the browser closed, MAX of them already, no transport in `msg`, `prepare` refused).
     * `prepare` puts the window's WebView in its browser's profile (null: the app's own WebView store, nothing to do).
     */
    boolean take(WebView parent, boolean userGesture, Message msg, Prepare prepare, Told told) {
        if (closed || live.size() >= MAX || msg == null || !(msg.obj instanceof WebView.WebViewTransport)) return false;
        WebView t = new WebView(parent.getContext());
        if (prepare != null && !prepare.prepare(t)) {
            t.destroy();
            return false;
        }
        WebSettings s = t.getSettings();
        s.setJavaScriptEnabled(false);
        s.setJavaScriptCanOpenWindowsAutomatically(false);
        s.setSupportMultipleWindows(false);
        s.setAllowFileAccess(false);
        s.setAllowContentAccess(false);
        s.setDomStorageEnabled(false);
        s.setBlockNetworkLoads(true);
        final boolean[] said = {false}, ended = {false};
        final Runnable[] self = new Runnable[1];
        final Runnable end = () -> {
            if (ended[0]) return;
            ended[0] = true;
            // (its timeout let go of, where it ends before)
            main.removeCallbacks(self[0]);
            live.remove(t);
            t.stopLoading();
            t.destroy();
        };
        self[0] = end;
        t.setWebViewClient(new WebViewClient() {
            void learnt(String u, boolean gesture) {
                if (said[0] || u == null || u.isEmpty() || "about:blank".equalsIgnoreCase(u)) return;
                said[0] = true;
                main.post(end);
                if (!closed) told.told(u, gesture);
            }

            @Override
            public boolean shouldOverrideUrlLoading(WebView view, WebResourceRequest req) {
                // (whether a person's gesture opened the window, as its browser's WebView said it: never this
                // WebView's own navigation's)
                learnt(req.getUrl().toString(), userGesture);
                return true;
            }

            @Override
            public void onPageStarted(WebView view, String u, android.graphics.Bitmap favicon) {
                // (where its first navigation was asked nothing of: learnt as it starts, its request answered empty)
                learnt(u, userGesture);
                view.stopLoading();
            }

            @Override
            public boolean onRenderProcessGone(WebView view, android.webkit.RenderProcessGoneDetail detail) {
                // (its page's process gone: this WebView done for, never the app with it)
                end.run();
                return true;
            }

            @Override
            public WebResourceResponse shouldInterceptRequest(WebView view, WebResourceRequest req) {
                return new WebResourceResponse("text/plain", "utf-8", 204, "No Content", null,
                        new java.io.ByteArrayInputStream(new byte[0]));
            }
        });
        live.put(t, end);
        ((WebView.WebViewTransport) msg.obj).setWebView(t);
        msg.sendToTarget();
        main.postDelayed(end, TIMEOUT_MS);
        return true;
    }

    /** Its browser closed: every window's WebView destroyed, none taken from now on. */
    void close() {
        closed = true;
        for (Runnable end : new java.util.ArrayList<>(live.values())) end.run();
        live.clear();
    }
}
