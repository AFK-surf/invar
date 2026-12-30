package dev.invar;

import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.atomic.AtomicInteger;

/** Pure-JDK unit tests for {@link LogicThreadGate}. */
public final class LogicThreadGateTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    private static void testNullIsNoOpWithoutStartingThread() {
        LogicThreadGate<String> gate = new LogicThreadGate<>();
        AtomicInteger creates = new AtomicInteger();
        boolean ran = gate.run(null, () -> {
            creates.incrementAndGet();
            return "logic";
        }, d -> false, d -> {
            throw new AssertionError("must not post null task");
        });
        check(!ran, "null task returns false");
        check(creates.get() == 0, "null task does not create logic dispatcher");
    }

    private static void testOneModeBlocksLogicCreation() {
        LogicThreadGate<String> gate = new LogicThreadGate<>();
        AtomicInteger creates = new AtomicInteger();
        boolean one = gate.decideMode(true, () -> {
            creates.incrementAndGet();
            return "logic";
        });
        check(one, "ONE mode stays true when no headless entry ran first");
        check(creates.get() == 0, "ONE mode creates no logic thread");
        check(gate.ensure(() -> {
            creates.incrementAndGet();
            return "logic";
        }) == null, "ensure returns null once locked in ONE mode");
        boolean ran = gate.run(() -> {
            throw new AssertionError("must not run in ONE mode");
        }, () -> {
            creates.incrementAndGet();
            return "logic";
        }, d -> false, d -> {
            throw new AssertionError("must not post in ONE mode");
        });
        check(!ran && creates.get() == 0, "run in ONE mode is a safe no-op");
    }

    private static void testHeadlessBeforeViewSharesSameDispatcher() {
        LogicThreadGate<String> gate = new LogicThreadGate<>();
        AtomicInteger creates = new AtomicInteger();
        List<String> events = new ArrayList<>();
        // Headless wake arrives before any view exists -> creates shared dispatcher once and posts.
        boolean ran = gate.run(() -> events.add("ran"), () -> "logic-" + creates.incrementAndGet(),
                d -> false, d -> events.add("posted:" + d));
        check(ran, "headless run dispatches");
        check(creates.get() == 1, "created once");
        check(events.equals(List.of("posted:logic-1")), "posted to logic-1");
        // Subsequent view construction sees shared dispatcher -> stays in two-thread mode (ONE == false) and reuses it.
        boolean one = gate.decideMode(true, () -> "logic-" + creates.incrementAndGet());
        check(!one, "view after headless wake stays in two-thread mode");
        check(creates.get() == 1, "view reuses existing logic dispatcher");
        check("logic-1".equals(gate.ensure(() -> "logic-" + creates.incrementAndGet())), "ensure returns same dispatcher");
    }

    private static void testInlineOnLogicThreadVsPostOffThread() {
        LogicThreadGate<String> gate = new LogicThreadGate<>();
        AtomicInteger creates = new AtomicInteger();
        List<String> events = new ArrayList<>();
        // Already on invar-logic -> executes synchronously inline without calling post.
        boolean inline = gate.run(() -> events.add("inline"), () -> "logic-" + creates.incrementAndGet(),
                d -> "logic-1".equals(d), d -> events.add("posted:" + d));
        check(inline && creates.get() == 1, "inline execution creates dispatcher once");
        check(events.equals(List.of("inline")), "onLogicThread=true runs inline synchronously");
        // Off-thread -> posts onto the same dispatcher.
        boolean off = gate.run(() -> events.add("off"), () -> "logic-" + creates.incrementAndGet(),
                d -> false, d -> events.add("posted:" + d));
        check(off && creates.get() == 1, "off-thread reuses same dispatcher");
        check(events.equals(List.of("inline", "posted:logic-1")), "onLogicThread=false posts");
    }

    private static void testConcurrentFirstInitializationCreatesOnce() throws Exception {
        LogicThreadGate<String> gate = new LogicThreadGate<>();
        AtomicInteger creates = new AtomicInteger();
        int threads = 16;
        CountDownLatch ready = new CountDownLatch(threads);
        CountDownLatch go = new CountDownLatch(1);
        CountDownLatch done = new CountDownLatch(threads);
        String[] got = new String[threads];
        for (int i = 0; i < threads; i++) {
            final int idx = i;
            new Thread(() -> {
                ready.countDown();
                try {
                    go.await();
                    if (idx == 0) {
                        check(!gate.decideMode(false, () -> "logic-" + creates.incrementAndGet()), "two-thread mode");
                    }
                    got[idx] = gate.ensure(() -> "logic-" + creates.incrementAndGet());
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                } finally {
                    done.countDown();
                }
            }).start();
        }
        ready.await();
        go.countDown();
        done.await();
        check(creates.get() == 1, "concurrent init created exactly once, got " + creates.get());
        for (int i = 0; i < threads; i++) {
            check("logic-1".equals(got[i]), "thread " + i + " got " + got[i]);
        }
    }

    public static void main(String[] args) throws Exception {
        testNullIsNoOpWithoutStartingThread();
        testOneModeBlocksLogicCreation();
        testHeadlessBeforeViewSharesSameDispatcher();
        testInlineOnLogicThreadVsPostOffThread();
        testConcurrentFirstInitializationCreatesOnce();
        System.out.println("  OK   LogicThreadGateTest (5/5 passed)");
    }
}
