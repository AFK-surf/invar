package dev.invar;

import java.util.HashSet;
import java.util.Set;

/**
 * The shares that came in ({@link Shares}) and that the app does not have yet, each known by the moment it came: by the clock that
 * runs since the device started, so it goes on from one process to the next. What an activity was started with came as that was first
 * made ({@link StartedWith#made}).
 */
final class SharesWaiting {
    /** The activities that were made in this process, by the moment each was first made in any. */
    private final Set<Long> made = new HashSet<>();
    /** The shares whose files are still being copied. */
    private final Set<Long> copied = new HashSet<>();
    /** The one that is there for the app to take, 0 for none. A newer one takes its place, as long as the app did not take it. */
    private long there;

    /** An activity is made in this process: whether it was made in it before. */
    synchronized boolean isMadeAgain(long activity) {
        return !made.add(activity);
    }

    synchronized void comes(long share) {
        copied.add(share);
    }

    /**
     * Its files are copied: whether it is there for the app now. It is not where there was nothing in it ({@code any} false),
     * nor where a newer one is there that the app did not take yet.
     */
    synchronized boolean isCopied(long share, boolean any) {
        copied.remove(share);
        if (!any || there > share) return false;
        there = share;
        return true;
    }

    /** The app takes the one that is there; 0 where none is. */
    synchronized long isTaken() {
        long taken = there;
        there = 0;
        return taken;
    }

    synchronized boolean has(long share) {
        return share == there || copied.contains(share);
    }
}
