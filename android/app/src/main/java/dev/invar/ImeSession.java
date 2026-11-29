package dev.invar;

/**
 * Pure-Java IME field & key-catcher session state machine coordinating the app thread and Android
 * main thread.
 *
 * <p>App-thread state tracks the focused editor session id ({@code appSession}) and key-catcher
 * generation ({@code appCatcherGen}), advancing monotonic non-zero values on every field change,
 * key-catcher switch (encoded as negative {@code fieldId}s), or explicit {@code imeLetGo()}
 * composition cancel.
 *
 * <p>Main-thread state keeps a single atomic snapshot ({@code mainCatching}, {@code mainImeAction},
 * {@code mainSession}, {@code mainCatcherGen}, {@code mainText}, {@code mainSelStart},
 * {@code mainSelEnd}) posted via {@code Host.setIme} so {@code MBView.onCreateInputConnection}
 * never reads torn cross-thread metadata.
 */
final class ImeSession {
    static final class PostDecision {
        final int session;
        final int catcherGen;
        final boolean sessionChanged;
        final boolean forceRestart;
        final boolean actionChanged;

        PostDecision(int session, int catcherGen, boolean sessionChanged, boolean forceRestart,
                     boolean actionChanged) {
            this.session = session;
            this.catcherGen = catcherGen;
            this.sessionChanged = sessionChanged;
            this.forceRestart = forceRestart;
            this.actionChanged = actionChanged;
        }
    }

    // ---- App thread state ----
    private int nextSession = 0;
    private int nextCatcherGen = 0;
    private int appFieldId = 0;
    private volatile int appSession = 0;
    private volatile int appCatcherGen = 0;
    private int lastPostedSession = 0;
    private int lastPostedCatcherGen = 0;
    private boolean lastPostedCatching = false;
    private int lastPostedAction = 0;

    // ---- Main thread state (only read/written on Host.main serial queue) ----
    private boolean mainActive = false;
    private boolean mainCatching = false;
    private int mainImeAction = 0;
    private int mainSession = 0;
    private int mainCatcherGen = 0;
    private String mainText = "";
    private int mainSelStart = 0;
    private int mainSelEnd = 0;

    private int bumpNext() {
        nextSession = (nextSession >= Integer.MAX_VALUE || nextSession < 0) ? 1 : nextSession + 1;
        return nextSession;
    }

    private int bumpNextCatcher() {
        nextCatcherGen = (nextCatcherGen >= Integer.MAX_VALUE || nextCatcherGen < 0) ? 1 : nextCatcherGen + 1;
        return nextCatcherGen;
    }

    /** Package-private test hook for verifying wrap-around past {@link Integer#MAX_VALUE}. */
    void setNextSessionForTest(int value) {
        nextSession = value;
    }

    /** Package-private test hook for verifying catcher generation wrap-around. */
    void setNextCatcherGenForTest(int value) {
        nextCatcherGen = value;
    }

    /**
     * App thread: hostapi::ime_field_session(fieldId).
     * Positive {@code fieldId} identifies a text editor session, negative identifies a key catcher
     * session (so direct KeyCatcher A -> KeyCatcher B switches advance {@code appCatcherGen}), and
     * {@code 0} clears both.
     */
    void onAppFieldSession(int fieldId) {
        if (fieldId == appFieldId) return;
        appFieldId = fieldId;
        if (fieldId > 0) {
            appCatcherGen = 0;
            appSession = bumpNext();
        } else if (fieldId < 0) {
            appSession = 0;
            appCatcherGen = bumpNextCatcher();
        } else {
            appSession = 0;
            appCatcherGen = 0;
        }
    }

    /** App thread: hostapi::ime_let_go() unconditionally advances the session to cancel composition. */
    void onAppLetGo() {
        appSession = bumpNext();
    }

    /**
     * App thread: hostapi::key_catch(on).
     * Entering catcher clears any editor session and ensures a non-zero catcher generation; leaving
     * catcher immediately zeroes {@code appCatcherGen} so in-flight {@code CatchInput} callbacks
     * queued on {@code toApp} are dropped.
     */
    void onAppKeyCatch(boolean on) {
        if (on) {
            appSession = 0;
            if (appFieldId > 0) appFieldId = 0;
            if (appCatcherGen == 0) {
                appCatcherGen = bumpNextCatcher();
            }
        } else {
            appCatcherGen = 0;
            if (appFieldId < 0) appFieldId = 0;
        }
    }

    /** App thread: hostapi::set_ime(active, ...). */
    PostDecision onAppSetIme(boolean active, boolean catching, int action, boolean cleared) {
        if (!active) {
            appFieldId = 0;
            appSession = 0;
            appCatcherGen = 0;
        } else if (catching) {
            appSession = 0;
            if (appFieldId > 0) appFieldId = 0;
            if (appCatcherGen == 0) {
                appCatcherGen = bumpNextCatcher();
            }
        } else {
            appCatcherGen = 0;
            if (appFieldId < 0) appFieldId = 0;
            if (appSession == 0) {
                appSession = bumpNext();
            }
        }
        boolean sessionChanged = (appSession != lastPostedSession)
                || (appCatcherGen != lastPostedCatcherGen)
                || (catching != lastPostedCatching);
        boolean actionChanged = active && !catching && !sessionChanged && (action != lastPostedAction);
        boolean discardBuffer = actionChanged && ((lastPostedAction == 4 && action != 4) || cleared);
        if (discardBuffer) {
            appSession = bumpNext();
            sessionChanged = true;
            actionChanged = false;
        }
        boolean anyChanged = sessionChanged || actionChanged;
        boolean forceRestart = active && sessionChanged;
        lastPostedSession = appSession;
        lastPostedCatcherGen = appCatcherGen;
        lastPostedCatching = catching;
        lastPostedAction = action;
        return new PostDecision(appSession, appCatcherGen, anyChanged, forceRestart, actionChanged);
    }

    /** App thread fence: accepts in-flight {@code MBInput} edits only for the live editor session. */
    boolean acceptAppEdit(int editSession) {
        return editSession > 0 && editSession == appSession;
    }

    /** App thread fence: accepts in-flight {@code CatchInput} events only for the live catcher gen. */
    boolean acceptAppCatcher(int gen) {
        return gen > 0 && gen == appCatcherGen;
    }

    int appSession() {
        return appSession;
    }

    int appCatcherGen() {
        return appCatcherGen;
    }

    /** Main thread: atomically applies the full IME snapshot captured when {@code setIme} was posted. */
    void applyMainSnapshot(boolean active, boolean catching, int imeAction, int session, int catcherGen,
                           String text, int selStart, int selEnd) {
        String safeText = text == null ? "" : text;
        int n = safeText.length();
        mainActive = active;
        mainCatching = active && catching;
        mainImeAction = (active && !catching) ? imeAction : 0;
        mainSession = (active && !catching) ? session : 0;
        mainCatcherGen = (active && catching) ? catcherGen : 0;
        mainText = safeText;
        mainSelStart = Math.max(0, Math.min(selStart, n));
        mainSelEnd = Math.max(0, Math.min(selEnd, n));
    }

    boolean mainActive() {
        return mainActive;
    }

    boolean mainCatching() {
        return mainCatching;
    }

    int mainImeAction() {
        return mainImeAction;
    }

    int mainSession() {
        return mainSession;
    }

    int mainCatcherGen() {
        return mainCatcherGen;
    }

    String mainText() {
        return mainText;
    }

    int mainSelStart() {
        return mainSelStart;
    }

    int mainSelEnd() {
        return mainSelEnd;
    }

    /** Main thread: whether an {@code MBInput} belonging to {@code connSession} is still active. */
    boolean isConnectionActive(int connSession) {
        return !mainCatching && connSession > 0 && connSession == mainSession;
    }

    /** Main thread: whether a {@code CatchInput} belonging to {@code gen} is still active. */
    boolean isCatcherActive(int gen) {
        return mainCatching && gen > 0 && gen == mainCatcherGen;
    }

    /**
     * Main thread: whether recreating {@code MBInput} should preserve the previous connection's
     * local edit buffer (only within the exact same editor session, e.g. same-field {@code imeAction}
     * change; never across field switches, {@code imeLetGo}, key-catcher, or blur/refocus).
     */
    boolean shouldPreserveBuffer(int prevConnSession) {
        return !mainCatching && prevConnSession > 0 && prevConnSession == mainSession;
    }
}
