package dev.invar;

import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Deque;
import java.util.List;
import java.util.function.Consumer;

final class MBView {
    volatile float density = 1f;
    static volatile float appDensity = 1f;
    static int pictureFrameCount;
    static Consumer<Runnable> sink;
    static final Deque<Runnable> retireQueue = new ArrayDeque<>();
    final List<Integer> canvasTouchActions = new ArrayList<>();

    static void reset() {
        appDensity = 1f;
        pictureFrameCount = 0;
        sink = null;
        retireQueue.clear();
    }

    int getLeft() {
        return 0;
    }

    int getTop() {
        return 0;
    }

    boolean dispatchTouchEvent(android.view.MotionEvent e) {
        canvasTouchActions.add(e.getActionMasked());
        return true;
    }

    void pictureFrame() {
        pictureFrameCount++;
    }

    void toApp(Runnable r) {
        if (r != null) r.run();
    }

    static void toRetire(Runnable r) {
        if (r == null) return;
        if (sink != null) sink.accept(r);
        else retireQueue.addLast(r);
    }

    static int drainRetire() {
        int count = retireQueue.size();
        for (int i = 0; i < count; i++) {
            Runnable r = retireQueue.pollFirst();
            if (r != null) r.run();
        }
        return count;
    }
}
