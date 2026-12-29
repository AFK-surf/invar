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

    /**
     * What another app shared into this one. An activity over another app ({@link OverActivity}) is there for that alone
     * and goes once it is done with: made anew, it is given it again, or it would stand there with nothing.
     */
    static Intent shared(boolean over, Bundle saved, Intent intent) {
        return over ? intent : now(saved, intent);
    }
}
