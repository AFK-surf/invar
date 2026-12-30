package android.view;

import android.content.Context;
import java.util.ArrayList;
import java.util.List;

public abstract class ViewGroup extends View implements ViewParent {
    public static class LayoutParams {
        public int width;
        public int height;

        public LayoutParams(int width, int height) {
            this.width = width;
            this.height = height;
        }
    }

    public static class MarginLayoutParams extends LayoutParams {
        public int leftMargin;
        public int topMargin;
        public int rightMargin;
        public int bottomMargin;

        public MarginLayoutParams(int width, int height) {
            super(width, height);
        }
    }

    public final List<View> children = new ArrayList<>();
    private View touchTarget;

    public ViewGroup(Context context) {
        super(context);
    }

    public void setClipChildren(boolean clipChildren) {}

    public void addView(View child, LayoutParams params) {
        child.parent = this;
        child.setLayoutParams(params);
        children.add(child);
    }

    public void addView(View child, int index, LayoutParams params) {
        child.parent = this;
        child.setLayoutParams(params);
        if (index < 0 || index >= children.size()) children.add(child);
        else children.add(index, child);
    }

    public int indexOfChild(View child) {
        return children.indexOf(child);
    }

    public void removeView(View child) {
        if (children.remove(child)) {
            child.parent = null;
            if (touchTarget == child) touchTarget = null;
        }
    }

    public boolean onInterceptTouchEvent(MotionEvent e) {
        return false;
    }

    @Override
    public boolean dispatchTouchEvent(MotionEvent e) {
        int action = e.getActionMasked();
        if (action == MotionEvent.ACTION_DOWN) {
            touchTarget = null;
            if (onInterceptTouchEvent(e)) {
                return onTouchEvent(e);
            }
            for (int i = children.size() - 1; i >= 0; i--) {
                View child = children.get(i);
                if (child.getVisibility() != VISIBLE) continue;
                MotionEvent copy = MotionEvent.obtain(e);
                copy.offsetLocation(-(child.getLeft() + child.getTranslationX()),
                        -(child.getTop() + child.getTranslationY()));
                boolean handled = child.dispatchTouchEvent(copy);
                copy.recycle();
                if (handled) {
                    touchTarget = child;
                    return true;
                }
            }
            return onTouchEvent(e);
        }
        if (touchTarget != null) {
            if (onInterceptTouchEvent(e)) {
                MotionEvent cancel = MotionEvent.obtain(e);
                cancel.offsetLocation(-(touchTarget.getLeft() + touchTarget.getTranslationX()),
                        -(touchTarget.getTop() + touchTarget.getTranslationY()));
                touchTarget = null;
                cancel.recycle();
                return true;
            }
            MotionEvent copy = MotionEvent.obtain(e);
            copy.offsetLocation(-(touchTarget.getLeft() + touchTarget.getTranslationX()),
                    -(touchTarget.getTop() + touchTarget.getTranslationY()));
            boolean handled = touchTarget.dispatchTouchEvent(copy);
            copy.recycle();
            if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) {
                touchTarget = null;
            }
            return handled;
        }
        return onTouchEvent(e);
    }
}
