package dev.invar;

/**
 * When a person's own input last reached a view, and which one it was (one more each time, 0 none). No Android class:
 * `android/url/InputMarkTest.java` runs it on a JDK.
 */
final class InputMark {
    /** A window's address, come at last, and whether a person's gesture set it off. */
    interface Told {
        void told(String url, boolean gesture);
    }

    /** The same, with the input there was as the window was asked for: how long before (ms, -1 none), and which. */
    interface TellWindow {
        void tell(String url, boolean gesture, long inputAge, long inputSeq);
    }

    private volatile long lastMs;
    private volatile long seq;

    void note(long nowMs) {
        lastMs = nowMs;
        seq++;
    }

    /** How long before `nowMs` the last one came, ms; -1 where none has. */
    long age(long nowMs) {
        return seq == 0 ? -1L : Math.max(0L, nowMs - lastMs);
    }

    /**
     * A window asked for at `nowMs`: what its address is told to as it comes. Which input there was is read here, not
     * then: another may have come since, and windows' addresses come in any order.
     */
    Told asked(long nowMs, TellWindow tell) {
        final long age = age(nowMs);
        final long which = seq;
        return (url, gesture) -> tell.tell(url, gesture, age, which);
    }
}
