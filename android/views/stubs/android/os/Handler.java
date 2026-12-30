package android.os;

import java.util.ArrayDeque;
import java.util.Deque;

public class Handler {
    private final Deque<Runnable> queue = new ArrayDeque<>();

    public Handler() {}

    public boolean post(Runnable r) {
        if (r != null) queue.addLast(r);
        return true;
    }

    public int drain() {
        int n = 0;
        Runnable r;
        while ((r = queue.pollFirst()) != null) {
            n++;
            r.run();
        }
        return n;
    }

    public void clear() {
        queue.clear();
    }

    public int pendingCount() {
        return queue.size();
    }
}
