package dev.invar;

import android.os.Handler;
import java.util.ArrayList;
import java.util.List;

final class Host {
    static MBView view;
    static final Handler main = new Handler();
    static final List<String> logs = new ArrayList<>();
    static int requestFrameCount;
    static Runnable onRequest;

    static void reset() {
        view = new MBView();
        main.clear();
        logs.clear();
        requestFrameCount = 0;
        onRequest = null;
    }

    static void requestFrame() {
        requestFrameCount++;
        if (onRequest != null) onRequest.run();
    }

    public static void log(String s) {
        logs.add(s);
    }

    static String said(String s) {
        return s == null ? "" : s;
    }
}
