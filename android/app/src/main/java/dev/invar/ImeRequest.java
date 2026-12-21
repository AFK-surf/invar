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
    private boolean pendingConfirm;
    private int pendingViewGen;
    private int pendingSession;
    private boolean retryConsumed;
    private boolean windowRebindConsumed;

    boolean owed() {
        return owed;
    }

    private boolean matchesTarget(int viewGen, int session) {
        return (pendingViewGen == 0 && pendingSession == 0)
                || (viewGen == pendingViewGen && session == pendingSession);
    }

    boolean owedFor(int viewGen, int session) {
        return owed && matchesTarget(viewGen, session);
    }

    boolean hasPendingShow() {
        return owed || pendingConfirm;
    }

    boolean hasPendingShowFor(int viewGen, int session) {
        return (owed || pendingConfirm) && matchesTarget(viewGen, session);
    }

    boolean dropIfTargetChanged(int viewGen, int session) {
        if ((owed || pendingConfirm) && !matchesTarget(viewGen, session)) {
            drop();
            return true;
        }
        return false;
    }

    void want() {
        owed = true;
    }

    void beginShow(int viewGen, int session) {
        owed = true;
        pendingConfirm = true;
        pendingViewGen = viewGen;
        pendingSession = session;
        retryConsumed = false;
        windowRebindConsumed = false;
    }

    boolean confirmShown(int viewGen) {
        if (!pendingConfirm || viewGen != pendingViewGen) return false;
        owed = false;
        pendingConfirm = false;
        retryConsumed = false;
        windowRebindConsumed = false;
        return true;
    }

    void drop() {
        owed = false;
        pendingConfirm = false;
        pendingViewGen = 0;
        pendingSession = 0;
        retryConsumed = false;
        windowRebindConsumed = false;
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

    /**
     * Minimum docked soft-keyboard overlap above the view foot (in dp) to count as an on-screen software keyboard
     * rather than a compact hardware-keyboard candidate/shortcut strip (~36-72 dp). Matches iOS
     * {@code MB_IME_SOFT_KB_MIN_OVER}.
     */
    static final float SOFT_KB_MIN_DP = 120f;

    /**
     * Whether an IME inset covering {@code overDp} dp above the view foot represents a docked on-screen software
     * keyboard (and not an empty/floating inset or a compact hardware-keyboard candidate bar).
     */
    static boolean isDockedSoftKeyboard(float overDp) {
        return overDp >= SOFT_KB_MIN_DP;
    }

    /**
     * Next value of the per-activity "docked soft keyboard was shown" flag after an IME insets update.
     * Only becomes {@code true} when the IME is visible over an active field with no physical keyboard attached
     * and its overlap reaches {@link #SOFT_KB_MIN_DP}.
     */
    static boolean nextSoftKbShown(boolean nowShown, float overDp, boolean imeActive, boolean hasHardwareKeyboard) {
        return nowShown && imeActive && !hasHardwareKeyboard && isDockedSoftKeyboard(overDp);
    }

    /**
     * Same as {@link #nextSoftKbShown(boolean, float, boolean, boolean)}, additionally honoring a
     * per-show hardware-key suppression flag so cached visible insets cannot re-arm hide-to-blur
     * after a physical keypress.
     */
    static boolean nextSoftKbShown(
            boolean nowShown,
            float overDp,
            boolean imeActive,
            boolean hasHardwareKeyboard,
            boolean hwKeySuppressed) {
        return !hwKeySuppressed && nextSoftKbShown(nowShown, overDp, imeActive, hasHardwareKeyboard);
    }

    /**
     * Whether an IME hide transition should blur the focused field ({@code Native.text(7)}): only when a docked
     * on-screen software keyboard was previously shown, the IME is now hidden, the field is still active (not
     * awaiting a newly requested keyboard), the window is focused, the edit epoch is valid, and no physical
     * keyboard is attached.
     */
    static boolean shouldBlurOnImeHide(
            boolean wasSoftKbShown,
            boolean nowShown,
            boolean imeActive,
            boolean imeAwaited,
            boolean windowFocused,
            int epoch,
            boolean hasHardwareKeyboard) {
        return wasSoftKbShown
                && !nowShown
                && imeActive
                && !imeAwaited
                && windowFocused
                && epoch != 0
                && !hasHardwareKeyboard;
    }

    /**
     * Whether a host view that already holds Android View focus should cycle focus
     * ({@code clearFocus(); requestFocus();}) to make {@code ImeFocusController} re-register it as the
     * served view: needed when a multi-display switch or IME rejection cleared {@code mServedView} while
     * {@code View.isFocused()} stayed {@code true} (making {@code requestFocus()} a no-op).
     */
    static boolean shouldReacquireFocusForIme(boolean viewHasFocus, boolean windowFocused, boolean immActive) {
        return viewHasFocus && windowFocused && !immActive;
    }

    /**
     * Whether a one-shot post-show recovery should re-run {@code restartInput} and {@code showSoftInput}
     * after a brief delay (e.g. when the IME service is migrating between displays and dropped the first
     * show request). Strictly false once the keyboard is visible or animating, the field blurred, the
     * window lost focus, or a physical keyboard is attached.
     */
    static boolean shouldRetryUnshownIme(
            boolean imeAwaited,
            boolean imeVisible,
            boolean imeMoving,
            boolean imeActive,
            boolean windowFocused,
            boolean hasHardwareKeyboard) {
        return imeAwaited
                && !imeVisible
                && !imeMoving
                && imeActive
                && windowFocused
                && !hasHardwareKeyboard;
    }

    boolean canRetry(
            int viewGen,
            int session,
            boolean imeVisible,
            boolean imeMoving,
            boolean imeActive,
            boolean windowFocused,
            boolean hasHardwareKeyboard) {
        return pendingConfirm
                && !retryConsumed
                && viewGen == pendingViewGen
                && session == pendingSession
                && shouldRetryUnshownIme(true, imeVisible, imeMoving, imeActive, windowFocused, hasHardwareKeyboard);
    }

    boolean shouldResumeOnWindowFocus(
            int viewGen,
            int session,
            boolean imeVisible,
            boolean imeMoving,
            boolean imeActive,
            boolean hasHardwareKeyboard) {
        return pendingConfirm
                && !retryConsumed
                && viewGen == pendingViewGen
                && session == pendingSession
                && !imeVisible
                && !imeMoving
                && imeActive
                && !hasHardwareKeyboard;
    }

    void consumeRetry() {
        retryConsumed = true;
        owed = true;
    }

    /**
     * Whether a host view that already holds View focus inside a focused window, yet remains
     * inactive in {@code InputMethodManager} even after cycling View focus, needs a one-frame
     * window-level IME focus rebind (because {@code mCurRootView} was detached). Stale local
     * {@code InputConnection} references must not veto this recovery.
     */
    static boolean shouldRebindWindowImeFocus(
            boolean viewHasFocus,
            boolean windowFocused,
            boolean immActiveAfterFocusCycle,
            boolean alreadyRebinding) {
        return viewHasFocus && windowFocused && !immActiveAfterFocusCycle && !alreadyRebinding;
    }

    boolean canRebindWindowImeFocus(
            int viewGen,
            int session,
            boolean viewHasFocus,
            boolean windowFocused,
            boolean immActiveAfterFocusCycle,
            boolean alreadyRebinding) {
        return hasPendingShowFor(viewGen, session)
                && !windowRebindConsumed
                && shouldRebindWindowImeFocus(viewHasFocus, windowFocused, immActiveAfterFocusCycle, alreadyRebinding);
    }

    void consumeWindowRebind() {
        windowRebindConsumed = true;
    }
}
