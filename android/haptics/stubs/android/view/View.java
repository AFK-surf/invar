package android.view;

import android.content.Context;

public class View {
    public final Context context = new Context();
    public boolean enabled = true;
    public int fallback = -1;

    public Context getContext() { return context; }
    public boolean isHapticFeedbackEnabled() { return enabled; }
    public boolean performHapticFeedback(int constant) {
        if (fallback != -1) throw new AssertionError("duplicate feedback");
        fallback = constant;
        return true;
    }
}
