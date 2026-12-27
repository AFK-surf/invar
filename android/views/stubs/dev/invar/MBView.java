package dev.invar;

import java.util.ArrayDeque;
import java.util.Deque;
import java.util.function.Consumer;

final class MBView {
    static int pictureFrameCount;
    static Consumer<Runnable> sink;
    static final Deque<Runnable> retireQueue = new ArrayDeque<>();

    static void reset() {
        pictureFrameCount = 0;
        sink = null;
        retireQueue.clear();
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
