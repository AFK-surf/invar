package dev.invar;

import java.util.function.Consumer;
import java.util.function.Predicate;
import java.util.function.Supplier;

/**
 * Pure-JDK state machine coordinating lazy creation of the single process-wide {@code invar-logic} dispatcher
 * between headless {@link Native#runOnLogic} entries and {@link MBView} mode selection ({@code ONE} vs two-thread).
 */
final class LogicThreadGate<D> {
    private boolean decided;
    private boolean one;
    private D dispatcher;

    /**
     * Decides single-thread ({@code ONE}) vs two-thread mode once when the first view is constructed.
     * If a headless entry already started the shared logic dispatcher before any view existed, two-thread mode is
     * preserved so the view shares the exact same thread that initialized single-thread runtime globals.
     */
    synchronized boolean decideMode(boolean wantOne, Supplier<D> create) {
        if (!decided) {
            decided = true;
            one = dispatcher == null && wantOne;
            if (!one && dispatcher == null) {
                dispatcher = create.get();
            }
        }
        return one;
    }

    /**
     * Returns the single shared logic dispatcher, creating it once if needed.
     * Returns {@code null} only if {@link #decideMode} already locked the process into single-thread {@code ONE} mode.
     */
    synchronized D ensure(Supplier<D> create) {
        if (decided && one) return null;
        if (dispatcher == null) {
            dispatcher = create.get();
        }
        return dispatcher;
    }

    /**
     * Dispatches {@code task} onto the shared logic dispatcher: ignores {@code null}, runs inline synchronously when
     * {@code onLogicThread} is true, and otherwise posts through {@code post}. Returns {@code false} if {@code task}
     * is {@code null} or the process is locked into {@code ONE} mode.
     */
    boolean run(Runnable task, Supplier<D> create, Predicate<D> onLogicThread, Consumer<D> post) {
        if (task == null) return false;
        D d = ensure(create);
        if (d == null) return false;
        if (onLogicThread.test(d)) {
            task.run();
        } else {
            post.accept(d);
        }
        return true;
    }
}
