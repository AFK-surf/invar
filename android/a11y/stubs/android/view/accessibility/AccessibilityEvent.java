package android.view.accessibility;

import android.view.View;

import java.util.ArrayList;
import java.util.List;

public final class AccessibilityEvent {
    public static final int TYPE_VIEW_CLICKED = 1;
    public static final int TYPE_WINDOW_CONTENT_CHANGED = 2048;
    public static final int TYPE_VIEW_HOVER_ENTER = 128;
    public static final int TYPE_VIEW_HOVER_EXIT = 256;
    public static final int TYPE_VIEW_ACCESSIBILITY_FOCUSED = 32768;
    public static final int TYPE_VIEW_ACCESSIBILITY_FOCUS_CLEARED = 65536;
    public static final int CONTENT_CHANGE_TYPE_SUBTREE = 1;

    public static int obtainedCount;

    public final int eventType;
    public int contentChangeTypes;
    public CharSequence packageName;
    public CharSequence className;
    public View sourceView;
    public int sourceVirtualId = -1;
    private final List<CharSequence> text = new ArrayList<>();

    private AccessibilityEvent(int eventType) {
        this.eventType = eventType;
    }

    public static AccessibilityEvent obtain(int eventType) {
        obtainedCount++;
        return new AccessibilityEvent(eventType);
    }

    public void setContentChangeTypes(int changeTypes) {
        this.contentChangeTypes = changeTypes;
    }

    public void setPackageName(CharSequence packageName) {
        this.packageName = packageName;
    }

    public void setClassName(CharSequence className) {
        this.className = className;
    }

    public void setSource(View source) {
        this.sourceView = source;
        this.sourceVirtualId = -1;
    }

    public void setSource(View root, int virtualDescendantId) {
        this.sourceView = root;
        this.sourceVirtualId = virtualDescendantId;
    }

    public List<CharSequence> getText() {
        return text;
    }
}
