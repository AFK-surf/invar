package android.view;

import android.content.Context;
import android.graphics.Rect;
import android.os.Bundle;
import android.view.accessibility.AccessibilityNodeInfo;

public class View {
    public static final int ACCESSIBILITY_LIVE_REGION_POLITE = 1;
    public static final int ACCESSIBILITY_LIVE_REGION_ASSERTIVE = 2;

    private final Context context;
    private ViewParent parent;

    public View(Context context) {
        this.context = context;
    }

    public Context getContext() {
        return context;
    }

    public void setParentForTest(ViewParent parent) {
        this.parent = parent;
    }

    public ViewParent getParent() {
        return parent;
    }

    public boolean postDelayed(Runnable action, long delayMillis) {
        return true;
    }

    public boolean removeCallbacks(Runnable action) {
        return true;
    }

    public void getLocationOnScreen(int[] outLocation) {
        outLocation[0] = 0;
        outLocation[1] = 0;
    }

    public boolean getGlobalVisibleRect(Rect r) {
        return false;
    }

    public void onInitializeAccessibilityNodeInfo(AccessibilityNodeInfo info) {}

    public void invalidate() {}

    public boolean performAccessibilityAction(int action, Bundle arguments) {
        return false;
    }
}
