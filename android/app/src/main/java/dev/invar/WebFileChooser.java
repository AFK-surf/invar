package dev.invar;

import java.util.ArrayList;
import java.util.HashMap;
import java.util.Iterator;
import java.util.List;
import java.util.Map;
import java.util.function.Consumer;

/**
 * Pure-JDK lifecycle table for embedded WebView {@code WebChromeClient.onShowFileChooser} callbacks.
 * Ensures every registered callback is invoked at most once and always completed with {@code null} on
 * cancellation or view destruction so WebView never permanently locks out future {@code <input type="file">} clicks.
 */
final class WebFileChooser<T> {
    static final int REQUEST_BASE = 0x7000;
    static final int REQUEST_SPAN = 0x1000;

    private static final class Pending<T> {
        final int ownerId;
        final Consumer<T[]> callback;

        Pending(int ownerId, Consumer<T[]> callback) {
            this.ownerId = ownerId;
            this.callback = callback;
        }
    }

    private final Map<Integer, Pending<T>> pending = new HashMap<>();
    private int nextOffset;

    /** Registers a callback under a unique request code in {@code [REQUEST_BASE, REQUEST_BASE + REQUEST_SPAN)}. */
    int register(int ownerId, Consumer<T[]> callback) {
        if (callback == null) return -1;
        synchronized (this) {
            for (int tries = 0; tries < REQUEST_SPAN; tries++) {
                int code = REQUEST_BASE + ((nextOffset++) & (REQUEST_SPAN - 1));
                if (!pending.containsKey(code)) {
                    pending.put(code, new Pending<>(ownerId, callback));
                    return code;
                }
            }
        }
        callback.accept(null);
        return -1;
    }

    /** Delivers a picker result (or {@code null} on cancel) for {@code requestCode}. */
    boolean deliver(int requestCode, T[] result) {
        if (requestCode < REQUEST_BASE || requestCode >= REQUEST_BASE + REQUEST_SPAN) return false;
        Pending<T> entry;
        synchronized (this) {
            entry = pending.remove(requestCode);
        }
        if (entry == null) return false;
        entry.callback.accept(result);
        return true;
    }

    /** Cancels one pending request (e.g. if launching the picker failed) without double-invoking. */
    void cancelRequest(int requestCode) {
        Pending<T> entry;
        synchronized (this) {
            entry = pending.remove(requestCode);
        }
        if (entry != null) {
            entry.callback.accept(null);
        }
    }

    /** Cancels all pending file choosers owned by {@code ownerId} (called when a WebView is destroyed). */
    void cancelOwner(int ownerId) {
        List<Pending<T>> gone = new ArrayList<>();
        synchronized (this) {
            Iterator<Map.Entry<Integer, Pending<T>>> it = pending.entrySet().iterator();
            while (it.hasNext()) {
                Map.Entry<Integer, Pending<T>> e = it.next();
                if (e.getValue().ownerId == ownerId) {
                    gone.add(e.getValue());
                    it.remove();
                }
            }
        }
        for (Pending<T> p : gone) {
            p.callback.accept(null);
        }
    }

    synchronized int pendingCount() {
        return pending.size();
    }
}
