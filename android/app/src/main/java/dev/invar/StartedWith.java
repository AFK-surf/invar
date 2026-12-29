package dev.invar;

import android.content.Intent;
import android.os.Bundle;

/** The intent that started the activity: a link, a notification's tap, a share, the browser coming back. */
final class StartedWith {
    private StartedWith() {}

    /**
     * It, where it is new; null where the system only gives it again. The system keeps it as it was, whatever was taken
     * off it here, for as long as the app is among the recent ones, and gives it again as it makes the activity anew:
     * after the app's process was ended (with what the activity saved), or as the person opens the app from the recent
     * ones. It was told to the app then; told again, it would take them to that link each time they come back. A new
     * one comes after that, to {@link MainActivity#onNewIntent}.
     */
    static Intent now(Bundle saved, Intent intent) {
        if (saved != null || intent == null) return null;
        return (intent.getFlags() & Intent.FLAG_ACTIVITY_LAUNCHED_FROM_HISTORY) != 0 ? null : intent;
    }

    /** Under these names an activity keeps when it was first made, and whether what was shared into it then still waits for the app. */
    private static final String MADE = "dev.invar.made", WAITS = "dev.invar.share.waits";

    /** The moment an activity is known by, in every process it is made in: when it was first made. What it was started with came then. */
    static long made(Bundle saved, long now) {
        long before = saved == null ? 0 : saved.getLong(MADE);
        return before != 0 ? before : now;
    }

    /**
     * What another app shared into the activity as it started it, where it is to be received: as it comes, and once more where the
     * activity is made anew in another process and the app did not have it as that was saved. An activity over another app
     * ({@link OverActivity}) is there for that alone, and is given it there also where the app had it, or it would stand there with
     * nothing. In a process that made the activity before ({@code again}) nothing is: what was begun in it goes on, and the app
     * still has what it had. (The intent may be one that came later there, {@link MainActivity#onNewIntent}.)
     */
    static Intent shared(boolean over, Bundle saved, Intent intent, boolean again) {
        if (saved == null) return over ? intent : now(saved, intent);
        return !again && (over || saved.getBoolean(WAITS)) ? intent : null;
    }

    static void keeps(Bundle out, long made, SharesWaiting waiting) {
        out.putLong(MADE, made);
        out.putBoolean(WAITS, waiting.has(made));
    }
}
