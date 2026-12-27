package dev.invar;

import android.content.Intent;
import java.util.ArrayDeque;
import java.util.function.BooleanSupplier;

// Run the production callback routing with a manually stepped main queue.
final class Host {
    static final android.app.Activity activity = new android.app.Activity();
    static final Host main = new Host();
    final ArrayDeque<Runnable> queue = new ArrayDeque<>();
    boolean post(Runnable work) { return queue.add(work); }
    static void requestFrame() {}
    static void log(String message) {
        if (message.contains("code=")) throw new AssertionError("callback logged");
    }
}

final class BrowserLogin {
    static Runnable fail;
    static boolean openTab(String url, Runnable failed, BooleanSupplier wanted) {
        fail = failed;
        return wanted.getAsBoolean();
    }
}

final class Native {
    static long lastSeq;
    static String lastError;
    static void webAuthBack(long seq, String url, String error) {
        lastSeq = seq;
        lastError = error;
    }
}

public class WebAuthTest {
    public static void main(String[] args) {
        String back = "dev.example://auth/back?code=test";
        assert !WebAuth.matchesCallback("dev.example", "dev.example", "back");
        assert !WebAuth.took(new Intent("other://auth/back"));
        Intent cold = new Intent(back);
        assert WebAuth.took(cold) && cold.getData() == null;
        assert back.equals(WebAuth.takePending()) && WebAuth.takePending() == null;

        assert WebAuth.open("HTTPS://example.org", 1);
        Host.main.queue.remove().run();
        Runnable stale = BrowserLogin.fail;
        assert !WebAuth.open("custom://example.org", 2);
        assert !WebAuth.open("https:///missing", 2);
        assert WebAuth.open("https://example.org", 2);
        // The first callback arrives before the queued second launch.
        assert WebAuth.took(new Intent(back)) && Native.lastSeq == 1;
        Host.main.queue.remove().run();
        stale.run();
        assert WebAuth.isWaiting() && Native.lastSeq == 1;
        assert WebAuth.took(new Intent(back)) && Native.lastSeq == 2;
        assert WebAuth.open("http://example.org", 3);
        Host.main.queue.remove().run();
        WebAuth.paused();
        WebAuth.resumed();
        assert Native.lastSeq == 3 && "cancelled".equals(Native.lastError);
        System.out.println("WebAuthTest: OK");
    }
}
