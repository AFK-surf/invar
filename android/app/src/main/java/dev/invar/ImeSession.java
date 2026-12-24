package dev.invar;

/**
 * Pure-JDK main-thread IME state machine for Android.
 * Owns the sole main-thread snapshot of active input target, causal edit epoch,
 * key-catcher mode, IME action, authoritative app baseline, live local edit buffer,
 * in-flight edit boundary, and view-switch round-trip synchronization fence.
 */
final class ImeSession {
    enum Action {
        NONE,
        SHOW_KEYBOARD,
        HIDE_KEYBOARD,
        RESTART_INPUT,
        UPDATE_SELECTION
    }

    static final class Snapshot {
        final boolean active;
        final boolean catching;
        final int imeAction;
        final int session;
        final boolean letGo;
        final String text;
        final int selStart;
        final int selEnd;
        final int taken;
        final int viewGen;

        Snapshot(boolean active, boolean catching, int imeAction, int session, boolean letGo,
                 String text, int selStart, int selEnd, int taken) {
            this(active, catching, imeAction, session, letGo, text, selStart, selEnd, taken, 1);
        }

        Snapshot(boolean active, boolean catching, int imeAction, int session, boolean letGo,
                 String text, int selStart, int selEnd, int taken, int viewGen) {
            this.active = active;
            this.catching = catching;
            this.imeAction = imeAction;
            this.session = session;
            this.letGo = letGo;
            this.text = text == null ? "" : text;
            this.selStart = selStart;
            this.selEnd = selEnd;
            this.taken = taken;
            this.viewGen = viewGen;
        }
    }

    static final class Decision {
        final Action action;
        /** The keyboard asked for too: a tap with it away, or a view made anew where it was up. */
        final boolean retryShowOnTap;
        final boolean invalidateConnection;
        final boolean syncEditableInPlace;

        Decision(Action action, boolean retryShowOnTap, boolean invalidateConnection, boolean syncEditableInPlace) {
            this.action = action;
            this.retryShowOnTap = retryShowOnTap;
            this.invalidateConnection = invalidateConnection;
            this.syncEditableInPlace = syncEditableInPlace;
        }
    }

    boolean mainActive;
    boolean mainCatching;
    int mainImeAction;
    int mainSession;
    int mainCatcherGen;
    /** Authoritative app-confirmed text and selection for the current epoch. */
    String appText = "";
    int appSelStart;
    int appSelEnd;
    /** Live local edit buffer for the current MBView in the current epoch. */
    String mainText = "";
    int mainSelStart;
    int mainSelEnd;
    int epochSentBase;
    /** Active view generation on the main thread (rejects late out-of-order snapshots from older views). */
    int currentViewGen = 1;
    /** Non-zero while awaiting an app-thread resync snapshot matching this viewGen after switching MBView. */
    int pendingViewSyncGen;
    /** The keyboard was up, or asked for, as the view before went: asked for again once the new one has the field. */
    private boolean keyboardWasWanted;

    boolean isAwaitingViewSync() {
        return pendingViewSyncGen != 0;
    }

    /**
     * Whether the input method must be started on the view again: a field or a key catcher has the focus and the system
     * talks to no live connection of the view's ({@code connected}), so a keyboard, even one on the screen, types
     * nowhere; or it was tapped with no keyboard seen, its session perhaps ended on the system's side alone.
     */
    boolean needsReconnect(boolean connected, boolean tappedWithKeyboardAway) {
        return mainActive && pendingViewSyncGen == 0 && (!connected || tappedWithKeyboardAway);
    }

    boolean isStaleViewSnapshot(Snapshot snap) {
        return snap.viewGen != currentViewGen;
    }

    static boolean allowsTextMenuAction(int activeViewGen, int vgen, int appImeEpoch, int targetEpoch) {
        return activeViewGen == vgen && (targetEpoch == 0 || appImeEpoch == targetEpoch);
    }

    /** A single atomic text replacement `[start, end) -> replacement` in buffer coordinates. */
    static final class EditOp {
        int start;
        int end;
        String replacement;

        EditOp(int start, int end, String replacement) {
            this.start = start;
            this.end = end;
            this.replacement = replacement == null ? "" : replacement;
        }
    }

    /**
     * Pure-JDK tracker that records text mutations inside an Android InputConnection batch.
     * Contiguous/overlapping edits coalesce into one op; disjoint multi-hunk edits (such as
     * deleteSurroundingText(1, 1) around a selection) are preserved in order so untouched
     * interior atomic spans retain their ids.
     */
    static final class EditTracker {
        private static final int MAX_OPS = 64;
        private final java.util.ArrayList<EditOp> ops = new java.util.ArrayList<>(4);
        boolean valid = true;

        void reset() {
            ops.clear();
            valid = true;
        }

        boolean hasEdits() {
            return valid && !ops.isEmpty();
        }

        int size() {
            return valid ? ops.size() : 0;
        }

        EditOp[] snapshot() {
            if (!valid || ops.isEmpty()) return null;
            EditOp[] out = new EditOp[ops.size()];
            for (int i = 0; i < ops.size(); i++) {
                EditOp o = ops.get(i);
                out[i] = new EditOp(o.start, o.end, o.replacement);
            }
            return out;
        }

        void record(int editStart, int deletedLen, String inserted) {
            if (deletedLen < 0) deletedLen = 0;
            String ins = inserted == null ? "" : inserted;
            if (deletedLen == 0 && ins.isEmpty()) return;
            if (!valid) return;
            int editEnd = editStart + deletedLen;
            if (!ops.isEmpty()) {
                EditOp last = ops.get(ops.size() - 1);
                int rEnd = last.start + last.replacement.length();
                if (editStart <= rEnd && editEnd >= last.start) {
                    int newStart = Math.min(last.start, editStart);
                    int extraAfter = Math.max(0, editEnd - rEnd);
                    int newEnd = last.end + extraAfter;
                    String prefix = editStart > last.start ? last.replacement.substring(0, editStart - last.start) : "";
                    String suffix = editEnd < rEnd ? last.replacement.substring(editEnd - last.start) : "";
                    last.start = newStart;
                    last.end = newEnd;
                    last.replacement = prefix + ins + suffix;
                    return;
                }
            }
            if (ops.size() >= MAX_OPS) {
                valid = false;
                ops.clear();
                return;
            }
            ops.add(new EditOp(editStart, editEnd, ins));
        }
    }

    /**
     * Pure-JDK event ordering queue for Android MBInput: ensures any key or boundary-delete event
     * emitted during an active beginBatchEdit()..endBatchEdit() block is delivered strictly AFTER
     * the batch's edited() text_composing/text_state snapshot (never jumping ahead of finishComposingText).
     */
    static final class InputQueue {
        interface Sink {
            void sendState(String text, int a, int b, int cs, int ce);
            default void sendStateWithOps(String text, int a, int b, int cs, int ce, EditOp[] ops) {
                sendState(text, a, b, cs, ce);
            }
            void sendKey(int keyCode, int mods);
            void sendDeleteAround(int before, int after);
        }

        private static final int KIND_KEY = 1;
        private static final int KIND_DELETE_AROUND = 2;

        private int batchDepth;
        private int[] pendingKinds = new int[4];
        private int[] pendingArg1 = new int[4];
        private int[] pendingArg2 = new int[4];
        private int pendingCount;

        int batchDepth() {
            return batchDepth;
        }

        void beginBatch() {
            batchDepth++;
        }

        boolean endBatch() {
            if (batchDepth > 0) batchDepth--;
            return batchDepth > 0;
        }

        void reset() {
            batchDepth = 0;
            pendingCount = 0;
        }

        /** Clear open batch nesting without discarding queued keys/deletes (for reconnect flush). */
        void clearBatchDepth() {
            batchDepth = 0;
        }

        /** Drop boundary deletes computed against a stale Editable while preserving queued keys. */
        void clearPendingDeletes() {
            int out = 0;
            for (int i = 0; i < pendingCount; i++) {
                if (pendingKinds[i] == KIND_DELETE_AROUND) continue;
                if (out != i) {
                    pendingKinds[out] = pendingKinds[i];
                    pendingArg1[out] = pendingArg1[i];
                    pendingArg2[out] = pendingArg2[i];
                }
                out++;
            }
            pendingCount = out;
        }

        private void enqueue(int kind, int a1, int a2) {
            if (pendingCount == pendingKinds.length) {
                int next = pendingKinds.length * 2;
                pendingKinds = java.util.Arrays.copyOf(pendingKinds, next);
                pendingArg1 = java.util.Arrays.copyOf(pendingArg1, next);
                pendingArg2 = java.util.Arrays.copyOf(pendingArg2, next);
            }
            pendingKinds[pendingCount] = kind;
            pendingArg1[pendingCount] = a1;
            pendingArg2[pendingCount] = a2;
            pendingCount++;
        }

        void emitOrQueueKey(int keyCode, int mods, Sink sink) {
            if (batchDepth > 0) {
                enqueue(KIND_KEY, keyCode, mods);
            } else {
                sink.sendKey(keyCode, mods);
            }
        }

        void emitOrQueueDeleteAround(int before, int after, Sink sink) {
            if (before <= 0 && after <= 0) return;
            if (batchDepth > 0) {
                enqueue(KIND_DELETE_AROUND, before, after);
            } else {
                sink.sendDeleteAround(before, after);
            }
        }

        void flush(boolean stateChanged, String text, int a, int b, int cs, int ce, Sink sink) {
            flush(stateChanged, text, a, b, cs, ce, null, sink);
        }

        void flush(boolean stateChanged, String text, int a, int b, int cs, int ce,
                   EditOp[] ops, Sink sink) {
            if (batchDepth > 0) return;
            if (stateChanged) {
                sink.sendStateWithOps(text, a, b, cs, ce, ops);
            }
            if (pendingCount == 0) return;
            int n = pendingCount;
            int[] kinds = java.util.Arrays.copyOf(pendingKinds, n);
            int[] a1 = java.util.Arrays.copyOf(pendingArg1, n);
            int[] a2 = java.util.Arrays.copyOf(pendingArg2, n);
            pendingCount = 0;
            for (int i = 0; i < n; i++) {
                if (kinds[i] == KIND_KEY) {
                    sink.sendKey(a1[i], a2[i]);
                } else if (kinds[i] == KIND_DELETE_AROUND) {
                    sink.sendDeleteAround(a1[i], a2[i]);
                }
            }
        }
    }

    /**
     * Whether an app-reported (appText, appA, appB) matches MBInput's last sent Editable state,
     * either directly (including in-place setComposingRegion over existing words) or with the active
     * composing span stripped (out-of-band marked text in EditorState / DocSurface Pinyin).
     */
    static boolean matchesAppState(String saidText, int saidA, int saidB, int saidCs, int saidCe,
                                   String appText, int appA, int appB) {
        String s = saidText == null ? "" : saidText;
        String t = appText == null ? "" : appText;
        int minApp = Math.min(appA, appB), maxApp = Math.max(appA, appB);
        if (t.equals(s) && minApp == Math.min(saidA, saidB) && maxApp == Math.max(saidA, saidB)) {
            return true;
        }
        boolean comp = saidCs >= 0 && saidCe > saidCs && saidCe <= s.length()
                && saidA == saidB && saidA >= saidCs && saidA <= saidCe;
        if (comp) {
            String stripped = s.substring(0, saidCs) + s.substring(saidCe);
            return t.equals(stripped) && minApp == saidCs && maxApp == saidCs;
        }
        return false;
    }

    /**
     * Framework key code to forward when a Backspace/Delete key hits the editable boundary
     * (1 = Backspace at start, 2 = Forward Delete at end, 0 = handled locally inside Editable).
     * Even if a composing span covers text on the other side of the caret (e.g. Gboard spell-check
     * region [0, n] with caret at 0), there is nothing on the deleted side to delete locally.
     */
    static int boundaryDeleteKeyCode(boolean back, int selStart, int selEnd, int textLen) {
        if (selStart < 0 || selEnd < 0 || selStart != selEnd) return 0;
        if (back) return selStart == 0 ? 1 : 0;
        return selEnd >= textLen ? 2 : 0;
    }

    /**
     * Before-cursor delete count to forward via Native.text(4, "", before, after) when deleteSurroundingText*
     * is called with a collapsed caret already at offset 0 (nothing before caret for super to delete).
     */
    static int boundaryDeleteBefore(int selStart, int selEnd, int before) {
        if (before <= 0 || selStart < 0 || selStart != selEnd) return 0;
        return selStart == 0 ? before : 0;
    }

    /**
     * After-cursor delete count to forward via Native.text(4, "", before, after) when deleteSurroundingText*
     * is called with a collapsed caret already at text end (nothing after caret for super to delete).
     */
    static int boundaryDeleteAfter(int selStart, int selEnd, int textLen, int after) {
        if (after <= 0 || selStart < 0 || selStart != selEnd) return 0;
        return selEnd >= textLen ? after : 0;
    }

    boolean isInFlightInEpoch(int imeSent, int taken) {
        return imeSent != epochSentBase && taken != imeSent;
    }

    /** hostapi ime_action_rich: a document's whose paste takes HTML. */
    static final int RICH = 8;

    /** The kind the keyboard is asked for: a document's is a plain field's (ImeKinds), nothing started again between. */
    static int keyboardKind(int action) {
        return action == RICH ? 0 : action;
    }

    /** Whether a paste is the app's Ctrl+V, reading the clipboard's HTML with its words: in a document that takes it,
     * with some there, and not a paste as plain text. */
    static boolean pasteReadsHtml(int action, boolean hasHtml, boolean plain) {
        return action == RICH && hasHtml && !plain;
    }

    boolean willRestartSameEpochEditorForActionChange(Snapshot snap) {
        if (snap.viewGen != currentViewGen) return false;
        if (pendingViewSyncGen != 0) return false;
        if (!snap.active || !mainActive || snap.catching || mainCatching) return false;
        if (snap.session != mainSession || snap.letGo) return false;
        boolean secretBoundary = (mainImeAction == 4) != (snap.imeAction == 4);
        return !secretBoundary && keyboardKind(snap.imeAction) != keyboardKind(mainImeAction);
    }

    void syncFromEditable(String text, int selStart, int selEnd) {
        String t = text == null ? "" : text;
        int n = t.length();
        mainText = t;
        mainSelStart = Math.max(0, Math.min(selStart, n));
        mainSelEnd = Math.max(0, Math.min(selEnd, n));
    }

    void recordLocalEdit(int epoch, String text, int selStart, int selEnd) {
        if (mainActive && !mainCatching && mainSession == epoch) {
            syncFromEditable(text, selStart, selEnd);
        }
    }

    void onViewSwitched(int nextViewGen, int imeSent, boolean keyboardWanted) {
        // (switched again before the app answered: what the first view had is what is owed still)
        keyboardWasWanted = (mainActive && keyboardWanted) || (pendingViewSyncGen != 0 && keyboardWasWanted);
        currentViewGen = nextViewGen;
        pendingViewSyncGen = nextViewGen;
        epochSentBase = imeSent;
    }

    Decision apply(Snapshot snap, int imeSent, boolean hasEditorConnection, boolean editableDiffers,
                   boolean editableCleared, boolean preserveLocalOnActionChange, boolean lifted,
                   boolean imeVisible) {
        if (pendingViewSyncGen != 0) {
            if (snap.viewGen != pendingViewSyncGen) {
                if (snap.active && !snap.catching && snap.session == mainSession) {
                    appText = snap.text;
                    appSelStart = snap.selStart;
                    appSelEnd = snap.selEnd;
                }
                return new Decision(Action.NONE, false, false, false);
            }
            pendingViewSyncGen = 0;
            epochSentBase = imeSent;
            boolean showAgain = keyboardWasWanted || lifted;
            keyboardWasWanted = false;
            boolean wasActive = mainActive;
            if (!snap.active) {
                mainActive = false;
                mainCatching = false;
                mainImeAction = 0;
                mainSession = 0;
                appText = "";
                appSelStart = 0;
                appSelEnd = 0;
                mainText = "";
                mainSelStart = 0;
                mainSelEnd = 0;
                return wasActive
                        ? new Decision(Action.HIDE_KEYBOARD, false, true, false)
                        : new Decision(Action.NONE, false, false, false);
            }
            mainActive = true;
            mainCatching = snap.catching;
            mainImeAction = snap.imeAction;
            mainSession = snap.session;
            if (snap.catching) {
                appText = "";
                appSelStart = 0;
                appSelEnd = 0;
                mainText = "";
                mainSelStart = 0;
                mainSelEnd = 0;
                mainCatcherGen++;
            } else {
                appText = snap.text;
                appSelStart = snap.selStart;
                appSelEnd = snap.selEnd;
                mainText = snap.text;
                mainSelStart = snap.selStart;
                mainSelEnd = snap.selEnd;
            }
            return new Decision(
                    !wasActive ? Action.SHOW_KEYBOARD : Action.RESTART_INPUT,
                    showAgain,
                    true,
                    false
            );
        }

        if (snap.viewGen != currentViewGen) {
            return new Decision(Action.NONE, false, false, false);
        }

        if (!snap.active) {
            boolean wasActive = mainActive;
            mainActive = false;
            mainCatching = false;
            mainImeAction = 0;
            mainSession = 0;
            appText = "";
            appSelStart = 0;
            appSelEnd = 0;
            mainText = "";
            mainSelStart = 0;
            mainSelEnd = 0;
            epochSentBase = imeSent;
            if (wasActive) {
                return new Decision(Action.HIDE_KEYBOARD, false, true, false);
            }
            return new Decision(Action.NONE, false, false, false);
        }

        boolean wasActive = mainActive;
        boolean sessionChanged = snap.session != mainSession;
        boolean catchingChanged = snap.catching != mainCatching;
        boolean actionChanged = keyboardKind(snap.imeAction) != keyboardKind(mainImeAction);
        boolean secretBoundary = (mainImeAction == 4) != (snap.imeAction == 4);
        boolean retryShowOnTap = wasActive && ImeRequest.retryOnTap(lifted, imeVisible);

        if (!wasActive || sessionChanged || catchingChanged || secretBoundary || snap.letGo) {
            mainActive = true;
            mainCatching = snap.catching;
            mainImeAction = snap.imeAction;
            mainSession = snap.session;
            if (snap.catching) {
                appText = "";
                appSelStart = 0;
                appSelEnd = 0;
                mainText = "";
                mainSelStart = 0;
                mainSelEnd = 0;
                mainCatcherGen++;
            } else {
                appText = snap.text;
                appSelStart = snap.selStart;
                appSelEnd = snap.selEnd;
                mainText = snap.text;
                mainSelStart = snap.selStart;
                mainSelEnd = snap.selEnd;
            }
            if (!wasActive || sessionChanged) {
                epochSentBase = imeSent;
            }
            return new Decision(
                    !wasActive ? Action.SHOW_KEYBOARD : Action.RESTART_INPUT,
                    retryShowOnTap,
                    true,
                    false
            );
        }

        if (!snap.catching) {
            appText = snap.text;
            appSelStart = snap.selStart;
            appSelEnd = snap.selEnd;
        }

        boolean inFlightInEpoch = isInFlightInEpoch(imeSent, snap.taken);
        mainImeAction = snap.imeAction;
        if (actionChanged) {
            if (!snap.catching && !preserveLocalOnActionChange) {
                mainText = snap.text;
                mainSelStart = snap.selStart;
                mainSelEnd = snap.selEnd;
            }
            return new Decision(Action.RESTART_INPUT, retryShowOnTap, true, false);
        }

        if (inFlightInEpoch || snap.catching) {
            return new Decision(Action.NONE, retryShowOnTap, false, false);
        }

        mainText = snap.text;
        mainSelStart = snap.selStart;
        mainSelEnd = snap.selEnd;
        if (!hasEditorConnection || !editableDiffers) {
            return new Decision(Action.NONE, retryShowOnTap, false, false);
        }
        if (editableCleared) {
            return new Decision(Action.RESTART_INPUT, retryShowOnTap, true, false);
        }
        return new Decision(Action.UPDATE_SELECTION, retryShowOnTap, false, true);
    }
}
