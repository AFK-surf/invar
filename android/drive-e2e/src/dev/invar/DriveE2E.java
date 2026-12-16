package dev.invar;

import android.app.Activity;
import android.os.Bundle;

/** Minimal harness Activity hosting the real MBView (two-thread EGL/GLES3 + Choreographer) without AndroidX Window/Kotlin. */
public class DriveE2E extends Activity {
    private MBView view;

    @Override
    protected void onCreate(Bundle b) {
        super.onCreate(b);
        Host.view = view = new MBView(this);
        setContentView(view);
    }

    @Override
    protected void onResume() {
        super.onResume();
        if (view != null) view.onResume();
    }

    @Override
    protected void onPause() {
        if (view != null) view.onPause();
        super.onPause();
    }
}
