package android.view;

import android.content.Context;
import android.graphics.Canvas;

public class View {
    public static final int VISIBLE = 0;
    public static final int INVISIBLE = 4;
    public static final int GONE = 8;

    private final Context context;
    ViewParent parent;
    private ViewGroup.LayoutParams layoutParams;
    private int visibility = VISIBLE;
    private int backgroundColor;
    private float translationX;
    private float translationY;
    public int bringToFrontCalls;

    public View(Context context) {
        this.context = context;
    }

    public Context getContext() {
        return context;
    }

    public ViewParent getParent() {
        return parent;
    }

    public void setWillNotDraw(boolean willNotDraw) {}

    public void setBackgroundColor(int color) {
        this.backgroundColor = color;
    }

    public int getBackgroundColor() {
        return backgroundColor;
    }

    public void setVisibility(int visibility) {
        this.visibility = visibility;
    }

    public int getVisibility() {
        return visibility;
    }

    public ViewGroup.LayoutParams getLayoutParams() {
        return layoutParams;
    }

    public void setLayoutParams(ViewGroup.LayoutParams params) {
        this.layoutParams = params;
    }

    public void setTranslationX(float x) {
        this.translationX = x;
    }

    public void setTranslationY(float y) {
        this.translationY = y;
    }

    public float getTranslationX() {
        return translationX;
    }

    public float getTranslationY() {
        return translationY;
    }

    public int getLeft() {
        return 0;
    }

    public int getTop() {
        return 0;
    }

    public int getWidth() {
        return 0;
    }

    public int getHeight() {
        return 0;
    }

    public void invalidate() {}

    public void draw(Canvas canvas) {}

    public boolean dispatchTouchEvent(MotionEvent e) {
        return onTouchEvent(e);
    }

    public boolean onTouchEvent(MotionEvent e) {
        return false;
    }

    public void bringToFront() {
        bringToFrontCalls++;
        if (parent instanceof ViewGroup) {
            ViewGroup g = (ViewGroup) parent;
            if (g.children.remove(this)) {
                g.children.add(this);
            }
        }
    }
}
