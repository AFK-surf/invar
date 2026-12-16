package dev.invar;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.function.BooleanSupplier;

/** Host-independent JVM unit tests for {@link UrlLaunchQueue}. */
public final class UrlLaunchQueueTest {
    private static int failures;

    private static void expect(String name, Object got, Object want) {
        if (got == null ? want != null : !got.equals(want)) {
            System.err.println("FAIL " + name + ": got=" + got + " want=" + want);
            failures++;
        }
    }

    public static void main(String[] args) throws Exception {
        // 1. Deterministic FIFO ordering, bounded capacity, cancellation gate, and failure/error isolation.
        List<String> seen = new ArrayList<>();
        List<String> failed = new ArrayList<>();
        List<String> errors = new ArrayList<>();
        UrlLaunchQueue manual = new UrlLaunchQueue(new UrlLaunchQueue.Ops() {
            @Override
            public boolean launch(boolean customTab, String url, Runnable onFailed, BooleanSupplier stillWanted) {
                seen.add((customTab ? "tab:" : "url:") + url);
                if ("https://throw.example".equals(url)) throw new RuntimeException("boom");
                return !"https://none.example".equals(url);
            }

            @Override
            public void onFailure(Runnable onFailed) {
                if (onFailed != null) onFailed.run();
            }

            @Override
            public void logError(String msg, Throwable error) {
                errors.add(msg + ":" + error.getMessage());
            }
        }, 4, false);

        expect("reject null", manual.enqueue(false, null, null), false);
        expect("reject empty", manual.enqueue(true, "", null), false);
        expect("enqueue 1", manual.enqueue(false, "https://a.example", () -> failed.add("a")), true);
        expect("enqueue 2", manual.enqueue(true, "https://none.example", () -> failed.add("none")), true);
        expect("enqueue 3", manual.enqueue(true, "https://throw.example", () -> failed.add("throw")), true);
        AtomicBoolean cancelledFlag = new AtomicBoolean(true);
        expect("enqueue 4 gated", manual.enqueue(true, "https://cancelled.example", () -> failed.add("cancelled"), cancelledFlag::get), true);
        expect("reject full", manual.enqueue(false, "https://overflow.example", () -> failed.add("overflow")), false);
        expect("pending count at cap", manual.pendingCount(), 4);

        // Cancel task 4 before it is drained: neither launch nor onFailed may run.
        cancelledFlag.set(false);

        expect("drain 1", manual.drainOne(), true);
        expect("drain 2", manual.drainOne(), true);
        expect("drain 3", manual.drainOne(), true);
        expect("drain 4 (cancelled)", manual.drainOne(), true);
        expect("drain empty", manual.drainOne(), false);

        expect("fifo order (cancelled skipped)", seen, Arrays.asList(
                "url:https://a.example",
                "tab:https://none.example",
                "tab:https://throw.example"));
        expect("failure callbacks fired for none + throw only", failed, Arrays.asList("none", "throw"));
        expect("error logged for throw", errors, Collections.singletonList("url-launch worker failed:boom"));

        // 2. Worker thread start() OOM recovery: queue must NOT wedge, pending task rolled back, next enqueue recovers.
        AtomicBoolean failStart = new AtomicBoolean(true);
        List<String> startErrors = Collections.synchronizedList(new ArrayList<>());
        List<String> recoveredSeen = Collections.synchronizedList(new ArrayList<>());
        UrlLaunchQueue startFail = new UrlLaunchQueue(new UrlLaunchQueue.Ops() {
            @Override
            public boolean launch(boolean customTab, String url, Runnable onFailed, BooleanSupplier stillWanted) {
                recoveredSeen.add(url);
                return true;
            }

            @Override
            public void onFailure(Runnable onFailed) {
                if (onFailed != null) onFailed.run();
            }

            @Override
            public void logError(String msg, Throwable error) {
                startErrors.add(msg + ":" + error.getClass().getSimpleName());
            }
        }, 4, true, t -> {
            if (failStart.get()) throw new OutOfMemoryError("pthread_create failed");
            t.start();
        });

        expect("enqueue fails when worker start throws OOM", startFail.enqueue(false, "https://first.example", null), false);
        expect("worker stays null after failed start", startFail.hasWorker(), false);
        expect("pending rolled back after failed start", startFail.pendingCount(), 0);
        expect("start error logged", startErrors, Collections.singletonList("url-launch worker start failed:OutOfMemoryError"));

        failStart.set(false);
        expect("enqueue recovers once start succeeds", startFail.enqueue(false, "https://recovered.example", null), true);
        expect("worker present after recovery", startFail.hasWorker(), true);
        expect("awaitIdle(Long.MAX_VALUE) no overflow", startFail.awaitIdle(Long.MAX_VALUE), true);
        startFail.shutdown();
        expect("recovered task ran", recoveredSeen, Collections.singletonList("https://recovered.example"));

        // 3. Async daemon worker thread isolation, non-blocking enqueue, default failure delivery, and survival after RuntimeException.
        CountDownLatch blockFirst = new CountDownLatch(1);
        CountDownLatch enteredFirst = new CountDownLatch(1);
        List<String> asyncSeen = Collections.synchronizedList(new ArrayList<>());
        AtomicInteger asyncFailures = new AtomicInteger();
        AtomicInteger asyncErrors = new AtomicInteger();
        String callerThread = Thread.currentThread().getName();
        List<String> workerThreads = Collections.synchronizedList(new ArrayList<>());

        UrlLaunchQueue async = new UrlLaunchQueue(new UrlLaunchQueue.Ops() {
            @Override
            public boolean launch(boolean customTab, String url, Runnable onFailed, BooleanSupplier stillWanted) {
                workerThreads.add(Thread.currentThread().getName());
                if ("https://slow.example".equals(url)) {
                    enteredFirst.countDown();
                    try {
                        blockFirst.await(5, TimeUnit.SECONDS);
                    } catch (InterruptedException ignored) {
                    }
                }
                asyncSeen.add((customTab ? "tab:" : "url:") + url);
                if ("https://crash.example".equals(url)) throw new IllegalStateException("binder dead");
                return !"https://missing.example".equals(url);
            }

            @Override
            public void onFailure(Runnable onFailed) {
                if (onFailed != null) onFailed.run();
            }

            @Override
            public void logError(String msg, Throwable error) {
                asyncErrors.incrementAndGet();
            }
        });

        expect("async enqueue slow", async.enqueue(false, "https://slow.example", null), true);
        expect("worker entered slow task", enteredFirst.await(5, TimeUnit.SECONDS), true);
        // Enqueueing while worker is blocked must return immediately without waiting for slow Binder IPC.
        expect("async enqueue crash while slow blocked", async.enqueue(true, "https://crash.example", asyncFailures::incrementAndGet), true);
        expect("async enqueue missing while slow blocked", async.enqueue(true, "https://missing.example", asyncFailures::incrementAndGet), true);
        expect("async enqueue after crash", async.enqueue(false, "https://after.example", null), true);
        blockFirst.countDown();
        expect("async awaitIdle", async.awaitIdle(5000), true);
        async.shutdown();
        expect("reject after shutdown", async.enqueue(false, "https://closed.example", null), false);

        expect("async fifo preserved", asyncSeen, Arrays.asList(
                "url:https://slow.example",
                "tab:https://crash.example",
                "tab:https://missing.example",
                "url:https://after.example"));
        expect("async failure count", asyncFailures.get(), 2);
        expect("async error count", asyncErrors.get(), 1);
        for (String tn : workerThreads) {
            expect("ran off caller thread", !tn.equals(callerThread), true);
            expect("worker thread name", tn, "invar-url-launch");
        }

        // 4. 5-arg enqueue forwards onCustomTabLaunched callback to Ops.launch.
        AtomicInteger ctCallbacks = new AtomicInteger();
        UrlLaunchQueue ctQueue = new UrlLaunchQueue(new UrlLaunchQueue.Ops() {
            @Override
            public boolean launch(boolean customTab, String url, Runnable onFailed, BooleanSupplier stillWanted) {
                return false;
            }

            @Override
            public boolean launch(
                    boolean customTab,
                    String url,
                    Runnable onFailed,
                    BooleanSupplier stillWanted,
                    Runnable onCustomTabLaunched) {
                if (customTab && onCustomTabLaunched != null) onCustomTabLaunched.run();
                return true;
            }

            @Override
            public void onFailure(Runnable onFailed) {
                if (onFailed != null) onFailed.run();
            }

            @Override
            public void logError(String msg, Throwable error) {
            }
        }, 4, false);
        expect("5-arg enqueue succeeds",
                ctQueue.enqueue(true, "https://auth.example/login", null, () -> true, ctCallbacks::incrementAndGet),
                true);
        expect("5-arg drain succeeds", ctQueue.drainOne(), true);
        expect("onCustomTabLaunched invoked once", ctCallbacks.get(), 1);

        if (failures != 0) throw new AssertionError(failures + " UrlLaunchQueue test(s) failed");
        System.out.println("UrlLaunchQueue tests passed");
    }
}
