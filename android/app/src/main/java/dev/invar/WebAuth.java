package dev.invar;

import android.app.Activity;
import android.content.Intent;
import android.net.Uri;
import java.util.concurrent.atomic.AtomicReference;

/**
 * The system's browser session on Android (an app's engine's web_auth, an app's core; iOS's
 * ASWebAuthenticationSession): the page in a Custom Tab on the app's task, and the browser sent back to the app's own
 * scheme, its package's (&lt;package&gt;://auth/…, MainActivity's intent filter), which the system hands to the app
 * as an intent. Unlike a loopback listener ({@link BrowserLogin}), nothing has to keep running while the person is in
 * the browser: a vendor's freezer (ColorOS's freezes a backgrounded app within seconds, its foreground service and
 * sockets with it) cannot leave the browser's way back unanswered, as the system thaws the app to hand it the intent.
 * Bringing the app's singleTask activity back closes the tab above it. The person back in the app without it (the
 * tab closed) is the session given up ("cancelled"), as iOS says it.
 */
final class WebAuth {
    /** A session's page is out, its end not told yet. */
    private static volatile boolean waiting;
    /** Monotonic generation of {@link #open(String, long)} to ignore stale async launches and failures. */
    private static volatile int gen;
    /** The app has left the front since (the tab came over it): its coming back without the way back is giving up. */
    private static boolean left;
    /** Cold-start OAuth callback URL buffered once (never logged or sent to system channel/tape) until taken. */
    private static final AtomicReference<String> pendingCallback = new AtomicReference<>();
    private static long activeSeq;

    private WebAuth() {}

    /** Whether a WebAuth session is currently waiting for a browser callback. */
    static boolean isWaiting() {
        return waiting;
    }

    /** The scheme the browser comes back on: the app's package (unique to each build: stable, beta, dev, invar). */
    static String scheme() {
        Activity a = Host.activity;
        return a != null ? a.getPackageName() : "";
    }

    /** Opens `url` in a Custom Tab (the system's browser where none takes one): false when nothing took it. */
    static boolean open(String url, long seq) {
        if (UrlParts.httpHost(url) == null) return false;
        return Host.main.post(() -> {
            // A replacement (including one started by a cancellation callback) may post first.
            if (seq <= activeSeq) return;
            activeSeq = seq;
            // (one under way was given up for this one by the host: android_host.c mb_host_web_auth)
            int myGen = ++gen;
            waiting = true;
            left = false;
            pendingCallback.set(null);
            java.util.function.BooleanSupplier stillWanted = () -> waiting && gen == myGen;
            Runnable failed = () -> {
                if (!waiting || gen != myGen) return;
                waiting = false;
                Native.webAuthBack(seq, null, "no browser here to open the page");
                Host.requestFrame();
            };
            if (!BrowserLogin.openTab(url, failed, stillWanted)) {
                if (!waiting || gen != myGen) return;
                waiting = false;
                String msg = Host.activity == null
                        ? "no browser here to open the page"
                        : "could not open browser right now";
                Native.webAuthBack(seq, null, msg);
                Host.requestFrame();
            }
        });
    }

    /** MainActivity paused: the tab over it, or the person elsewhere. */
    static void paused() {
        if (waiting) left = true;
    }

    /** Pure scheme/host match for this build's OAuth callback URL ({@code <package>://auth/...}). */
    static boolean matchesCallback(String ownScheme, String scheme, String host) {
        return ownScheme != null && !ownScheme.isEmpty() && ownScheme.equals(scheme) && "auth".equals(host);
    }

    /** An intent the app was brought back or started with: true when it is the browser coming back on the scheme. */
    static boolean took(Intent intent) {
        Uri data = intent != null ? intent.getData() : null;
        String own = scheme();
        if (data == null || !matchesCallback(own, data.getScheme(), data.getHost())) return false;
        String url = data.toString();
        intent.setData(null);
        if (!waiting) {
            // The process was killed while the user was in the browser and cold-started on the callback intent:
            // stash the callback URL in memory (never log its code/query or broadcast via system channel/tape)
            // so the engine can consume it once via mb_host_web_auth_take_pending().
            pendingCallback.set(url);
            Host.log("web auth: buffered cold-start callback");
            Host.requestFrame();
            return true;
        }
        waiting = false;
        gen++;
        Host.log("web auth: back from the browser");
        Native.webAuthBack(activeSeq, url, null);
        Host.requestFrame();
        return true;
    }

    /** Consumes and returns a buffered cold-start OAuth callback URL once (null when none). */
    static String takePending() {
        return pendingCallback.getAndSet(null);
    }

    /** MainActivity resumed: back in the app without the browser having come back is the session given up. */
    static void resumed() {
        if (!waiting || !left) return;
        waiting = false;
        gen++;
        Host.log("web auth: back in the app without signing in");
        Native.webAuthBack(activeSeq, null, "cancelled");
        Host.requestFrame();
    }
}
