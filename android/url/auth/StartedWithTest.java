package dev.invar;

import android.content.Intent;
import android.os.Bundle;

// What started the app is told to it once, however often the system makes the activity anew.
public class StartedWithTest {
    private static Intent link() {
        return new Intent("https://example.org/join").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
    }

    public static void main(String[] args) {
        Intent first = link();
        assert StartedWith.now(null, first) == first;
        // Its process was ended: the activity comes with what it saved, and with the intent as it was.
        assert StartedWith.now(new Bundle(), link()) == null;
        // It was closed, and is opened from the recent ones: nothing saved, the same intent.
        assert StartedWith.now(null, link().addFlags(Intent.FLAG_ACTIVITY_LAUNCHED_FROM_HISTORY)) == null;
        assert StartedWith.now(null, null) == null;
        // What was shared: the same, but over another app, where the activity is there for it alone.
        assert StartedWith.shared(false, null, first) == first;
        assert StartedWith.shared(false, new Bundle(), first) == null;
        assert StartedWith.shared(true, null, first) == first;
        assert StartedWith.shared(true, new Bundle(), first) == first;
        assert !WebAuth.took(null);
        System.out.println("StartedWithTest: OK");
    }
}
