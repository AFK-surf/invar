package dev.invar;

/**
 * The soft keyboard asked for and not yet taken by the input method (main thread): asked again as what it waited on
 * comes (the window's focus, the view served), until it is taken or let go of.
 */
final class ImeRequest {
    /** The window and its input method, as the host asks them. */
    interface Port {
        boolean windowFocused();

        /** InputMethodManager.showSoftInput: false while the view is not the one it serves, the request dropped. */
        boolean show();
    }

    private boolean owed;

    boolean owed() {
        return owed;
    }

    void want() {
        owed = true;
    }

    void drop() {
        owed = false;
    }

    /**
     * Wanted, the input method then started ({@code start}: a restartInput, which makes the view's connection there and
     * then), then asked: owed before the connection is made, so a refusal ahead of it is asked again as it comes.
     */
    boolean wantAround(Runnable start, Port port) {
        owed = true;
        start.run();
        return ask(port);
    }

    /**
     * Whether the view takes the focus to start the input method on it: unless another view that is itself an editor
     * (a page's field) has it; a container or nothing focused does not keep it from the app's field.
     */
    static boolean takesFocus(boolean focusedElsewhere, boolean thatIsEditor) {
        return !focusedElsewhere || !thatIsEditor;
    }

    /** What is owed asked for, where it can be now; whether it was taken. Refused or too early, it stays owed. */
    boolean ask(Port port) {
        if (!owed || !port.windowFocused() || !port.show()) return false;
        owed = false;
        return true;
    }

    /** A tap with the keyboard away asks for it again, whatever became of an asking before it. */
    static boolean retryOnTap(boolean lifted, boolean visible) {
        return lifted && !visible;
    }

    /**
     * How far the soft keyboard reaches over the host view's bottom edge, in pixels.
     * In edge-to-edge mode ({@code edgeToEdge == true}, including {@code over()}), the view extends to the window's
     * bottom edge (zero bottom margin), so the inset is measured directly from the window bottom without subtracting
     * {@code barsBottom} (keeping {@code frame_h + ime_inset() == full_h}). Outside edge-to-edge mode, the view is
     * already inset above {@code barsBottom}.
     */
    static int imeOverPx(boolean edgeToEdge, int imeBottom, int barsBottom) {
        int over = edgeToEdge ? imeBottom : imeBottom - barsBottom;
        return Math.max(0, over);
    }
}
